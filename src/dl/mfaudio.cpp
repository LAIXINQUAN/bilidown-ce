// dl/mfaudio.cpp —— 用 Windows 自带的 Media Foundation 把音频容器转成 mp3。
//
// 为什么需要这条路径：ffmpeg 是这个项目唯一的外部程序依赖，而它在这里只干
// 三件事 —— mp3 转码、remux 回退（自写 remux 已经覆盖主路径）、以及探测。
// 把 mp3 转码搬到 MF 之后，正常下载流程里 ffmpeg 一次都不会被调用。
//
// 解码：IMFSourceReader 直接读 .m4s（fMP4 分片）里的 AAC，输出 PCM。
// 编码：MFT_CATEGORY_AUDIO_ENCODER 里那个 "MP3 Encoder ACM Wrapper MFT"。
//
// 两个刻意的取舍：
//   * 采样率跟随源。b 站音频常见 24kHz AAC，MF 默认会好心把它上采样到
//     48kHz；那只是凭空空转一倍样本，文件更大、音质一点没多。这里在
//     SetCurrentMediaType 里显式要源采样率，MF 会照办（已实测 24k 可行）。
//   * 码率取该采样率下的最高档。24kHz 的 MP3 上限是 80kbps（MPEG-2 Layer III
//     的规范限制，不是 MF 偷工减料）；44.1k/48k 上限 320kbps。
//
// 线程：调用方是工作线程，本文件自己 CoInitializeEx(MTA) + MFStartup，
// 用完成对释放。若调用线程已经是 STA，CoInitializeEx 会返回
// RPC_E_CHANGED_MODE —— 那种情况下 COM 本来就可用，继续走并把
// 计数记成「不需要 Uninitialize」。
#include "dl/mfaudio.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <mferror.h>

#include "core/log.h"

namespace bd {
namespace {

// MF 的 ACM wrapper 在某些机器上把 GetOutputStreamInfo 的 cbSize 报成 0，
// 那表示「尺寸由调用方定」。给一个足够大的块就够：MP3 一帧最多 1441 字节，
// 32KB 已经是余量充足的上限。
constexpr DWORD kFallbackOutSize = 32768;

struct ComMfScope {
    bool comOwned = false;
    bool mfStarted = false;

    ComMfScope() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr)) {
            comOwned = true;
        } else if (hr == RPC_E_CHANGED_MODE) {
            // 调用线程已是 STA：COM 可用，但不是我们初始化的，不能 Uninitialize
            comOwned = false;
        } else {
            logf("[mf] CoInitializeEx failed hr=0x%08lX", static_cast<unsigned long>(hr));
        }
        if (SUCCEEDED(MFStartup(MF_VERSION))) mfStarted = true;
        else logf("[mf] MFStartup failed");
    }

    ~ComMfScope() {
        if (mfStarted) MFShutdown();
        if (comOwned) CoUninitialize();
    }
};

std::string w2u8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// 找系统自带的 MP3 编码器。名字里有 "MP3" 的就是它；Windows 只带这一个。
IMFTransform* findMp3Encoder() {
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_AUDIO_ENCODER, MFT_ENUM_FLAG_ALL,
                         nullptr, nullptr, &acts, &count)))
        return nullptr;

    IMFTransform* enc = nullptr;
    for (UINT32 i = 0; i < count && enc == nullptr; ++i) {
        LPWSTR name = nullptr;
        UINT32 cch = 0;
        if (SUCCEEDED(acts[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &cch)) && name) {
            if (wcsstr(name, L"MP3")) {
                if (FAILED(acts[i]->ActivateObject(IID_PPV_ARGS(&enc)))) enc = nullptr;
            }
            CoTaskMemFree(name);
        }
    }
    for (UINT32 i = 0; i < count; ++i) acts[i]->Release();
    CoTaskMemFree(acts);
    return enc;
}

// 该采样率 + 声道数下码率最高的输出类型。枚举顺序是按码率降序的，
// 所以第一个匹配就是最高档。
IMFMediaType* pickOutputType(IMFTransform* enc, UINT32 rate, UINT32 channels) {
    for (DWORD i = 0;; ++i) {
        IMFMediaType* t = nullptr;
        if (FAILED(enc->GetOutputAvailableType(0, i, &t))) return nullptr;
        UINT32 r = 0, c = 0;
        t->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &r);
        t->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &c);
        if (r == rate && c == channels) return t;
        t->Release();
    }
}

// 编码器会话：喂 PCM、收 mp3、写文件。
//
// 这里的循环结构是踩过坑才定下来的：
//   · ProcessOutput 返回 NEED_MORE_INPUT 表示「等更多输入」，是正常出口；
//   · ProcessInput 返回 NOTACCEPTING 表示「先收输出再重发这一块」，必须重试；
//   · DRAIN 之后只能收输出，收到 NEED_MORE_INPUT 就是彻底结束，绝不能再灌数据。
//     第一版把这三件事混成一个 drain 标志，导致 DRAIN 后重灌 PCM 无限循环。
struct Mp3Writer {
    IMFTransform* enc = nullptr;
    std::FILE* fp = nullptr;
    MFT_OUTPUT_STREAM_INFO osi{};
    long long bytes = 0;

    bool init(IMFTransform* encoder, std::FILE* file) {
        enc = encoder;
        fp = file;
        if (FAILED(enc->GetOutputStreamInfo(0, &osi))) return false;
        if (osi.cbSize == 0) osi.cbSize = kFallbackOutSize;
        return true;
    }

    // 把编码器当前能吐的输出全部收下来写盘。
    // 返回 false 只有一种情况：ProcessOutput 真出错。
    bool drainOutput() {
        for (;;) {
            IMFSample* sample = nullptr;
            if ((osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) == 0) {
                IMFMediaBuffer* buf = nullptr;
                MFCreateSample(&sample);
                MFCreateMemoryBuffer(osi.cbSize, &buf);
                sample->AddBuffer(buf);
                buf->Release();
            }
            MFT_OUTPUT_DATA_BUFFER out{};
            out.dwStreamID = 0;
            out.pSample = sample;
            DWORD status = 0;
            const HRESULT hr = enc->ProcessOutput(0, 1, &out, &status);

            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                if (sample) sample->Release();
                if (out.pEvents) out.pEvents->Release();
                return true;
            }
            if (FAILED(hr)) {
                logf("[mf] ProcessOutput hr=0x%08lX", static_cast<unsigned long>(hr));
                if (sample) sample->Release();
                if (out.pEvents) out.pEvents->Release();
                return false;
            }

            IMFMediaBuffer* ob = nullptr;
            if (out.pSample && SUCCEEDED(out.pSample->GetBufferByIndex(0, &ob))) {
                BYTE* p = nullptr;
                DWORD len = 0;
                if (SUCCEEDED(ob->Lock(&p, nullptr, &len))) {
                    std::fwrite(p, 1, len, fp);
                    bytes += (long long)len;
                    ob->Unlock();
                }
                ob->Release();
            }
            if (osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) {
                if (out.pSample) out.pSample->Release();
            } else if (sample) {
                sample->Release();
            }
            if (out.pEvents) out.pEvents->Release();
        }
    }

    // 灌一块 PCM。满了就先收再重试同一块。
    bool feed(const BYTE* data, DWORD len, LONGLONG timeHns, LONGLONG durHns) {
        auto makeSample = [&](IMFSample** outSample) -> bool {
            IMFMediaBuffer* buf = nullptr;
            MFCreateSample(outSample);
            MFCreateMemoryBuffer(len, &buf);
            BYTE* p = nullptr;
            buf->Lock(&p, nullptr, nullptr);
            std::memcpy(p, data, len);
            buf->Unlock();
            buf->SetCurrentLength(len);
            (*outSample)->AddBuffer(buf);
            buf->Release();
            (*outSample)->SetSampleTime(timeHns);
            (*outSample)->SetSampleDuration(durHns);
            return true;
        };

        IMFSample* s = nullptr;
        makeSample(&s);
        HRESULT hr = enc->ProcessInput(0, s, 0);
        s->Release();

        if (hr == MF_E_NOTACCEPTING) {
            // 编码器吃满了：先收输出腾地方，再重发同一块
            if (!drainOutput()) return false;
            makeSample(&s);
            hr = enc->ProcessInput(0, s, 0);
            s->Release();
            if (FAILED(hr)) {
                logf("[mf] ProcessInput(retry) hr=0x%08lX", static_cast<unsigned long>(hr));
                return false;
            }
        } else if (FAILED(hr)) {
            logf("[mf] ProcessInput hr=0x%08lX", static_cast<unsigned long>(hr));
            return false;
        }
        return drainOutput();
    }
};

}  // namespace

bool encodeMp3WithMF(const std::wstring& audioIn,
                     const std::wstring& outMp3,
                     std::function<void(double)> onPercent,
                     std::string* err,
                     const CancelCheck& cancel) {
    auto fail = [&](const char* msg) -> bool {
        if (err) *err = msg;
        return false;
    };

    if (audioIn.empty() || outMp3.empty()) return fail("mfaudio: empty path");

    ComMfScope com;

    IMFSourceReader* reader = nullptr;
    HRESULT hr = MFCreateSourceReaderFromURL(audioIn.c_str(), nullptr, &reader);
    if (FAILED(hr)) {
        logf("[mf] 打不开源 %s hr=0x%08lX", w2u8(audioIn).c_str(),
             static_cast<unsigned long>(hr));
        return fail("mfaudio: cannot open source");
    }

    // 源采样率/声道：MP3 得跟它对齐，否则就是白上采样
    UINT32 srcRate = 0, srcCh = 0;
    {
        IMFMediaType* native = nullptr;
        if (SUCCEEDED(reader->GetNativeMediaType(0, 0, &native))) {
            native->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &srcRate);
            native->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &srcCh);
            native->Release();
        }
    }
    if (srcRate == 0 || srcCh == 0) {
        logf("[mf] 源里没有音频流：%s", w2u8(audioIn).c_str());
        reader->Release();
        return fail("mfaudio: no audio stream");
    }

    // 请求 16bit PCM，并显式要源采样率（不写就是 MF 自作主张上采样）
    {
        IMFMediaType* pcm = nullptr;
        MFCreateMediaType(&pcm);
        pcm->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        pcm->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        pcm->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        pcm->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, srcRate);
        pcm->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, srcCh);
        hr = reader->SetCurrentMediaType(0, nullptr, pcm);
        pcm->Release();
    }
    if (FAILED(hr)) {
        logf("[mf] 解不出 PCM hr=0x%08lX（源=%s）", static_cast<unsigned long>(hr),
             w2u8(audioIn).c_str());
        reader->Release();
        return fail("mfaudio: cannot decode to PCM");
    }

    UINT32 rate = 0, channels = 0;
    {
        IMFMediaType* cur = nullptr;
        if (SUCCEEDED(reader->GetCurrentMediaType(0, &cur))) {
            cur->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
            cur->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
            cur->Release();
        }
    }
    if (rate == 0 || channels == 0) {
        reader->Release();
        return fail("mfaudio: bad PCM format");
    }

    // 时长：进度要用
    LONGLONG durHns = 0;
    {
        PROPVARIANT v{};
        PropVariantInit(&v);
        if (SUCCEEDED(reader->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE,
                                                       MF_PD_DURATION, &v)))
            durHns = (LONGLONG)v.uhVal.QuadPart;
        PropVariantClear(&v);
    }

    IMFTransform* enc = findMp3Encoder();
    if (!enc) {
        reader->Release();
        return fail("mfaudio: no MP3 encoder MFT");
    }

    // 输出类型：该采样率下的最高码率
    {
        IMFMediaType* outType = pickOutputType(enc, rate, channels);
        if (!outType) {
            logf("[mf] MP3 编码器不接受 %u Hz / %u ch", rate, channels);
            enc->Release();
            reader->Release();
            return fail("mfaudio: unsupported sample rate");
        }
        UINT32 bps = 0;
        outType->GetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &bps);
        logf("[mf] %u Hz %u ch -> mp3 %u kbps", rate, channels, bps * 8 / 1000);
        hr = enc->SetOutputType(0, outType, 0);
        outType->Release();
    }
    if (FAILED(hr)) {
        enc->Release();
        reader->Release();
        return fail("mfaudio: SetOutputType failed");
    }

    // 输入类型：16bit PCM
    {
        IMFMediaType* inType = nullptr;
        MFCreateMediaType(&inType);
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        inType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        inType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channels);
        inType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        inType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        inType->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, channels * 2);
        inType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, rate * channels * 2);
        inType->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
        hr = enc->SetInputType(0, inType, 0);
        inType->Release();
    }
    if (FAILED(hr)) {
        enc->Release();
        reader->Release();
        return fail("mfaudio: SetInputType failed");
    }

    enc->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    enc->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    enc->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    std::FILE* fp = _wfopen(outMp3.c_str(), L"wb");
    if (!fp) {
        enc->Release();
        reader->Release();
        return fail("mfaudio: cannot create output file");
    }

    Mp3Writer writer;
    if (!writer.init(enc, fp)) {
        std::fclose(fp);
        enc->Release();
        reader->Release();
        return fail("mfaudio: GetOutputStreamInfo failed");
    }

    // 进度节流：编码很快，每 0.5% 一次就够，回调多了反而拖 UI
    double lastPct = -1.0;
    auto emit = [&](double pct) {
        if (!onPercent) return;
        if (pct < 0.0) pct = 0.0;
        if (pct > 100.0) pct = 100.0;
        if (lastPct < 0.0 || pct - lastPct >= 0.5 || pct >= 100.0) {
            lastPct = pct;
            onPercent(pct);
        }
    };
    emit(0.0);

    bool ok = true;
    bool canceled = false;
    long long pcmBytes = 0;
    for (;;) {
        // 取消：转码是纯本地 CPU 活，没有任何阻塞点，靠每样本轮询旗标收手。
        if (cancel && cancel()) { canceled = true; ok = false; break; }
        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample* sample = nullptr;
        hr = reader->ReadSample(0, 0, nullptr, &flags, &ts, &sample);
        if (FAILED(hr)) {
            logf("[mf] ReadSample hr=0x%08lX", static_cast<unsigned long>(hr));
            ok = false;
            break;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (sample) sample->Release();
            break;
        }
        if (!sample) continue;

        IMFMediaBuffer* buf = nullptr;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf))) {
            BYTE* p = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(buf->Lock(&p, nullptr, &len))) {
                const UINT32 frames = len / (channels * 2);
                const LONGLONG dur = (LONGLONG)frames * 10000000LL / (LONGLONG)rate;
                if (!writer.feed(p, len, ts, dur)) ok = false;
                else pcmBytes += (long long)len;
                buf->Unlock();
            }
            buf->Release();
        }
        sample->Release();
        if (!ok) break;

        if (durHns > 0 && ts > 0) emit((double)ts * 100.0 / (double)durHns);
    }

    // 收尾：DRAIN 只发一次，之后纯收输出
    if (ok) {
        enc->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        ok = writer.drainOutput();
        enc->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    }

    std::fclose(fp);
    enc->Release();
    reader->Release();

    if (canceled) {
        // 取消不是失败：把半成品删掉，让上层按 Canceled 收场
        if (err) *err = "canceled";
        ::DeleteFileW(outMp3.c_str());
        return false;
    }
    if (!ok || writer.bytes <= 0) {
        ::DeleteFileW(outMp3.c_str());
        return fail("mfaudio: encode failed");
    }

    logf("[mf] mp3 ok: %lld 字节（PCM %lld 字节）", writer.bytes, pcmBytes);
    emit(100.0);
    return true;
}

}  // namespace bd
