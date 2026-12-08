// 自写 MP4 重封装：把 B 站的分片 mp4（video.m4s / audio.m4s）拼成普通 mp4。
//
// 设计约束：
//   * 只搬字节，不碰编码数据 —— 每个样本原样拷贝；
//   * 不依赖 ffmpeg / 第三方库，只用 Win32 + STL；
//   * 读用内存映射，写按块流式，峰值内存 ≈ moov 的大小。
//
// 输出结构：ftyp + moov(前置) + mdat，数据按「片段内先视频块、后音频块」交替铺，
// 顺序播放时不用来回跳。分片盒子（moof/styp/sidx/mvex）全部丢掉，重建 stbl 六表。

#include "dl/mp4remux.h"

#include <vector>
#include <string>
#include <utility>

namespace bd {
namespace {

// ------------------------------------------------------------------ 字节序

inline uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
inline uint64_t be64(const uint8_t* p) {
    return ((uint64_t)be32(p) << 32) | be32(p + 4);
}
inline uint32_t fourcc(const char* s) {
    return ((uint32_t)(uint8_t)s[0] << 24) | ((uint32_t)(uint8_t)s[1] << 16) |
           ((uint32_t)(uint8_t)s[2] << 8) | (uint8_t)s[3];
}

// ------------------------------------------------------------------ 只读映射

struct MappedFile {
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE map = nullptr;
    const uint8_t* data = nullptr;
    uint64_t size = 0;

    ~MappedFile() { close(); }

    void close() {
        if (data) { UnmapViewOfFile(data); data = nullptr; }
        if (map) { CloseHandle(map); map = nullptr; }
        if (file != INVALID_HANDLE_VALUE) { CloseHandle(file); file = INVALID_HANDLE_VALUE; }
        size = 0;
    }

    bool open(const std::wstring& path) {
        close();
        file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER li{};
        if (!GetFileSizeEx(file, &li) || li.QuadPart <= 0) { close(); return false; }
        size = (uint64_t)li.QuadPart;
        map = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!map) { close(); return false; }
        data = (const uint8_t*)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
        if (!data) { close(); return false; }
        return true;
    }
};

// ------------------------------------------------------------------ 盒遍历

struct BoxRef {
    uint32_t type = 0;
    uint64_t off = 0;
    uint64_t size = 0;
    uint64_t hdr = 0;
    uint64_t body() const { return off + hdr; }
    uint64_t end() const { return off + size; }
};

std::vector<BoxRef> listBoxes(const uint8_t* base, uint64_t start, uint64_t end) {
    std::vector<BoxRef> out;
    uint64_t p = start;
    while (p + 8 <= end) {
        const uint8_t* h = base + p;
        uint64_t sz = be32(h);
        const uint32_t tp = be32(h + 4);
        uint64_t hdr = 8;
        if (sz == 1) {
            if (p + 16 > end) break;
            sz = be64(h + 8);
            hdr = 16;
        } else if (sz == 0) {
            sz = end - p;
        }
        if (sz < hdr || p + sz > end) break;
        out.push_back(BoxRef{tp, p, sz, hdr});
        p += sz;
    }
    return out;
}

bool findBox(const std::vector<BoxRef>& v, const char* four, BoxRef* out) {
    const uint32_t want = fourcc(four);
    for (const auto& b : v) {
        if (b.type == want) {
            if (out) *out = b;
            return true;
        }
    }
    return false;
}

// 沿子路径找，如 {"mdia","minf","stbl","stsd"}
bool findPath(const uint8_t* base, uint64_t start, uint64_t end,
              std::initializer_list<const char*> path, BoxRef* out) {
    BoxRef cur{};
    uint64_t cs = start, ce = end;
    for (const char* name : path) {
        if (!findBox(listBoxes(base, cs, ce), name, &cur)) return false;
        cs = cur.body();
        ce = cur.end();
    }
    if (out) *out = cur;
    return true;
}

std::vector<uint8_t> slice(const uint8_t* base, const BoxRef& b) {
    return std::vector<uint8_t>(base + b.off, base + b.off + b.size);
}

// ------------------------------------------------------------------ 写盒

struct Writer {
    std::vector<uint8_t> buf;

    size_t begin(const char* four) {
        const size_t at = buf.size();
        u32(0);
        for (int i = 0; i < 4; ++i) u8((uint8_t)four[i]);
        return at;
    }
    size_t beginFull(const char* four, uint8_t ver, uint32_t flags) {
        const size_t at = begin(four);
        u8(ver);
        u8((uint8_t)((flags >> 16) & 0xFF));
        u8((uint8_t)((flags >> 8) & 0xFF));
        u8((uint8_t)(flags & 0xFF));
        return at;
    }
    void end(size_t at) {
        const uint32_t sz = (uint32_t)(buf.size() - at);
        buf[at + 0] = (uint8_t)(sz >> 24);
        buf[at + 1] = (uint8_t)(sz >> 16);
        buf[at + 2] = (uint8_t)(sz >> 8);
        buf[at + 3] = (uint8_t)sz;
    }

    void u8(uint8_t v) { buf.push_back(v); }
    void u16(uint32_t v) { u8((uint8_t)(v >> 8)); u8((uint8_t)v); }
    void u32(uint32_t v) {
        u8((uint8_t)(v >> 24)); u8((uint8_t)(v >> 16)); u8((uint8_t)(v >> 8)); u8((uint8_t)v);
    }
    void u64(uint64_t v) { u32((uint32_t)(v >> 32)); u32((uint32_t)v); }
    void zeros(size_t n) { buf.insert(buf.end(), n, 0); }
    void bytes(const uint8_t* p, size_t n) { buf.insert(buf.end(), p, p + n); }
    void bytes(const std::vector<uint8_t>& v) { buf.insert(buf.end(), v.begin(), v.end()); }
    void matrixUnit() {
        u32(0x00010000); u32(0); u32(0);
        u32(0); u32(0x00010000); u32(0);
        u32(0); u32(0); u32(0x40000000);
    }
};

// ------------------------------------------------------------------ 轨道模型

struct Sample {
    uint64_t srcOff = 0;
    uint32_t size = 0;
    uint32_t dur = 0;
    int32_t cto = 0;
    bool sync = true;
};

struct Track {
    uint32_t id = 0;
    uint32_t timescale = 1000;
    uint64_t mediaDur = 0;
    bool isAudio = false;

    std::vector<uint8_t> tkhd;
    std::vector<uint8_t> mdhd;
    std::vector<uint8_t> hdlr;
    std::vector<uint8_t> stsd;
    std::vector<uint8_t> dinf;

    uint32_t trexDur = 0;
    uint32_t trexSize = 0;
    uint32_t trexFlags = 0;

    std::vector<Sample> samples;
    std::vector<uint32_t> chunkCount;   // 每块样本数；一块 = 一个 trun

    uint32_t firstCto() const { return samples.empty() ? 0 : (uint32_t)samples[0].cto; }
    uint64_t durInMovie(uint32_t movTs) const {
        if (timescale == 0) return 0;
        return (mediaDur * (uint64_t)movTs + timescale / 2) / timescale;
    }
};

size_t mdhdDurationOffset(const std::vector<uint8_t>& box) {
    return (box[8] == 1) ? 8 + 4 + 8 + 8 + 4 : 8 + 4 + 4 + 4 + 4;
}
size_t tkhdDurationOffset(const std::vector<uint8_t>& box) {
    return (box[8] == 1) ? 8 + 4 + 8 + 8 + 4 + 4 : 8 + 4 + 4 + 4 + 4 + 4;
}
void setU32(std::vector<uint8_t>& b, size_t at, uint32_t v) {
    if (at + 4 > b.size()) return;
    b[at] = (uint8_t)(v >> 24); b[at + 1] = (uint8_t)(v >> 16);
    b[at + 2] = (uint8_t)(v >> 8);  b[at + 3] = (uint8_t)v;
}
void setU64(std::vector<uint8_t>& b, size_t at, uint64_t v) {
    if (at + 8 > b.size()) return;
    setU32(b, at, (uint32_t)(v >> 32));
    setU32(b, at + 4, (uint32_t)v);
}
void setDuration(std::vector<uint8_t>& box, size_t off, uint64_t v) {
    if (box.size() < 12) return;
    if (box[8] == 1) setU64(box, off, v);
    else setU32(box, off, (uint32_t)v);
}

// ------------------------------------------------------------------ 解析 moov

bool parseMoovTrack(const uint8_t* base, const BoxRef& trak, Track& t, std::string* err) {
    BoxRef tkhd{}, mdhd{}, hdlr{}, stsd{}, dinf{};

    if (!findPath(base, trak.body(), trak.end(), {"tkhd"}, &tkhd)) {
        if (err) *err = "trak/tkhd missing";
        return false;
    }
    if (!findPath(base, trak.body(), trak.end(), {"mdia", "mdhd"}, &mdhd) ||
        !findPath(base, trak.body(), trak.end(), {"mdia", "hdlr"}, &hdlr) ||
        !findPath(base, trak.body(), trak.end(), {"mdia", "minf", "stbl", "stsd"}, &stsd)) {
        if (err) *err = "trak/mdia/stbl incomplete";
        return false;
    }
    const bool hasDinf = findPath(base, trak.body(), trak.end(), {"mdia", "minf", "dinf"}, &dinf);

    t.tkhd = slice(base, tkhd);
    t.mdhd = slice(base, mdhd);
    t.hdlr = slice(base, hdlr);
    t.stsd = slice(base, stsd);
    if (hasDinf) t.dinf = slice(base, dinf);

    {
        const uint8_t* p = base + mdhd.body();
        t.timescale = (p[0] == 1) ? be32(p + 4 + 8 + 8) : be32(p + 4 + 4 + 4);
        if (t.timescale == 0) t.timescale = 1000;
    }
    {
        const uint8_t* p = base + tkhd.body();
        t.id = (p[0] == 1) ? be32(p + 4 + 8 + 8) : be32(p + 4 + 4 + 4);
    }
    // hdlr：fullbox(4) + pre_defined(4) 之后是 handler_type
    if (hdlr.size >= 16) t.isAudio = (be32(base + hdlr.body() + 8) == fourcc("soun"));
    return true;
}

void applyTrex(const uint8_t* base, const BoxRef& moov, Track& t) {
    BoxRef mvex{};
    if (!findBox(listBoxes(base, moov.body(), moov.end()), "mvex", &mvex)) return;
    for (const auto& b : listBoxes(base, mvex.body(), mvex.end())) {
        if (b.type != fourcc("trex")) continue;
        const uint8_t* p = base + b.body();
        if (be32(p + 4) != t.id) continue;
        t.trexDur = be32(p + 12);
        t.trexSize = be32(p + 16);
        t.trexFlags = be32(p + 20);
        return;
    }
}

// ------------------------------------------------------------------ 解析分片

bool parseFragment(const uint8_t* base, uint64_t size, Track& t, std::string* err) {
    uint64_t prevDataEnd = 0;

    for (const auto& moof : listBoxes(base, 0, size)) {
        if (moof.type != fourcc("moof")) continue;

        uint64_t moofDataEnd = 0;
        bool firstTraf = true;

        for (const auto& traf : listBoxes(base, moof.body(), moof.end())) {
            if (traf.type != fourcc("traf")) continue;

            BoxRef tfhd{};
            if (!findBox(listBoxes(base, traf.body(), traf.end()), "tfhd", &tfhd)) {
                if (err) *err = "traf/tfhd missing";
                return false;
            }
            const uint8_t* f = base + tfhd.body();
            const uint32_t ff = ((uint32_t)f[1] << 16) | ((uint32_t)f[2] << 8) | f[3];
            uint64_t fp = 4;
            const uint32_t trackId = be32(f + fp);
            fp += 4;
            const bool mine = (trackId == t.id);
            if (!mine) { firstTraf = false; continue; }

            // 数据基址
            uint64_t baseOff;
            if (ff & 0x000001) {
                baseOff = be64(f + fp);
                fp += 8;
            } else if (ff & 0x020000) {
                baseOff = moof.off;
            } else {
                baseOff = firstTraf ? moof.off : prevDataEnd;
            }
            if (ff & 0x000002) fp += 4;    // sample_description_index
            uint32_t defDur = 0, defSize = 0, defFlags = 0;
            if (ff & 0x000008) { defDur = be32(f + fp); fp += 4; }
            if (ff & 0x000010) { defSize = be32(f + fp); fp += 4; }
            if (ff & 0x000020) { defFlags = be32(f + fp); fp += 4; }
            if (defDur == 0) defDur = t.trexDur;
            if (defSize == 0) defSize = t.trexSize;
            if (defFlags == 0) defFlags = t.trexFlags;

            uint64_t cursor = baseOff;
            bool haveCursor = false;

            for (const auto& trun : listBoxes(base, traf.body(), traf.end())) {
                if (trun.type != fourcc("trun")) continue;

                const uint8_t* r = base + trun.body();
                const uint32_t tf = ((uint32_t)r[1] << 16) | ((uint32_t)r[2] << 8) | r[3];
                uint64_t rp = 4;
                const uint32_t count = be32(r + rp);
                rp += 4;

                if (tf & 0x000001) {
                    const int32_t d = (int32_t)be32(r + rp);
                    rp += 4;
                    cursor = (uint64_t)((int64_t)baseOff + d);
                    haveCursor = true;
                } else if (!haveCursor) {
                    cursor = baseOff;
                    haveCursor = true;
                }

                uint32_t firstFlags = 0;
                if (tf & 0x000004) { firstFlags = be32(r + rp); rp += 4; }

                const bool hasDur = (tf & 0x000100) != 0;
                const bool hasSize = (tf & 0x000200) != 0;
                const bool hasFlags = (tf & 0x000400) != 0;
                const bool hasCto = (tf & 0x000800) != 0;
                const uint32_t per = (hasDur ? 4u : 0u) + (hasSize ? 4u : 0u) +
                                     (hasFlags ? 4u : 0u) + (hasCto ? 4u : 0u);
                if (per == 0) {
                    if (err) *err = "trun without per-sample fields";
                    return false;
                }
                if (rp + (uint64_t)count * per > trun.size) {
                    if (err) *err = "trun truncated";
                    return false;
                }

                t.chunkCount.push_back(count);

                for (uint32_t i = 0; i < count; ++i) {
                    Sample s;
                    uint32_t dur = defDur, flags = defFlags;
                    if (hasDur) { dur = be32(r + rp); rp += 4; }
                    s.size = hasSize ? be32(r + rp) : defSize;
                    if (hasSize) rp += 4;
                    if (hasFlags) { flags = be32(r + rp); rp += 4; }
                    else if (i == 0 && firstFlags) { flags = firstFlags; }
                    if (hasCto) { s.cto = (int32_t)be32(r + rp); rp += 4; }
                    s.dur = dur;
                    s.sync = (flags & 0x00010000u) == 0;   // sample_is_non_sync_sample
                    s.srcOff = cursor;
                    cursor += s.size;
                    t.samples.push_back(s);
                }
            }
            if (cursor > moofDataEnd) moofDataEnd = cursor;
            firstTraf = false;
        }
        if (moofDataEnd > 0) prevDataEnd = moofDataEnd;
    }

    if (t.samples.empty()) {
        if (err) *err = "no samples in fragments";
        return false;
    }
    for (const auto& s : t.samples) t.mediaDur += s.dur;
    if (t.chunkCount.empty()) t.chunkCount.push_back((uint32_t)t.samples.size());
    return true;
}

// 从分片文件里取出主轨（音频文件取 soun 轨）
bool loadFragmentTrack(MappedFile& mf, Track& t, bool wantAudio, std::string* err) {
    BoxRef moov{};
    if (!findBox(listBoxes(mf.data, 0, mf.size), "moov", &moov)) {
        if (err) *err = "moov missing";
        return false;
    }
    std::vector<BoxRef> traks;
    for (const auto& b : listBoxes(mf.data, moov.body(), moov.end()))
        if (b.type == fourcc("trak")) traks.push_back(b);
    if (traks.empty()) {
        if (err) *err = "no trak";
        return false;
    }

    Track pick;
    bool got = false;
    for (const auto& tk : traks) {
        Track cand;
        std::string e;
        if (!parseMoovTrack(mf.data, tk, cand, &e)) continue;
        if (cand.isAudio != wantAudio) continue;
        pick = std::move(cand);
        got = true;
        break;
    }
    if (!got) {
        if (!parseMoovTrack(mf.data, traks.front(), pick, err)) return false;
    }
    applyTrex(mf.data, moov, pick);
    if (!parseFragment(mf.data, mf.size, pick, err)) return false;
    t = std::move(pick);
    return true;
}

// ------------------------------------------------------------------ 生成 moov

void writeStbl(Writer& w, const Track& t, const std::vector<uint64_t>& chunkOff, bool co64) {
    const size_t stbl = w.begin("stbl");

    w.bytes(t.stsd);

    // stts：时长游程编码
    {
        std::vector<std::pair<uint32_t, uint32_t>> runs;
        for (const auto& s : t.samples) {
            if (!runs.empty() && runs.back().second == s.dur) runs.back().first++;
            else runs.push_back({1, s.dur});
        }
        const size_t at = w.beginFull("stts", 0, 0);
        w.u32((uint32_t)runs.size());
        for (const auto& r : runs) { w.u32(r.first); w.u32(r.second); }
        w.end(at);
    }

    // ctts：只在存在非零 composition offset 时写
    {
        bool any = false;
        int32_t minCto = 0;
        for (const auto& s : t.samples) {
            if (s.cto != 0) any = true;
            if (s.cto < minCto) minCto = s.cto;
        }
        if (any) {
            std::vector<std::pair<uint32_t, int32_t>> runs;
            for (const auto& s : t.samples) {
                if (!runs.empty() && runs.back().second == s.cto) runs.back().first++;
                else runs.push_back({1, s.cto});
            }
            const size_t at = w.beginFull("ctts", (minCto < 0) ? 1 : 0, 0);
            w.u32((uint32_t)runs.size());
            for (const auto& r : runs) { w.u32(r.first); w.u32((uint32_t)r.second); }
            w.end(at);
        }
    }

    // stss：有非同步样本才写
    {
        std::vector<uint32_t> sync;
        for (size_t i = 0; i < t.samples.size(); ++i)
            if (t.samples[i].sync) sync.push_back((uint32_t)i + 1);
        if (sync.size() != t.samples.size()) {
            const size_t at = w.beginFull("stss", 0, 0);
            w.u32((uint32_t)sync.size());
            for (uint32_t s : sync) w.u32(s);
            w.end(at);
        }
    }

    // stsc：每块样本数（相邻相同就合并）
    {
        struct Ent { uint32_t firstChunk; uint32_t perChunk; };
        std::vector<Ent> ent;
        for (size_t i = 0; i < t.chunkCount.size(); ++i) {
            const uint32_t n = t.chunkCount[i];
            if (ent.empty() || ent.back().perChunk != n)
                ent.push_back({(uint32_t)i + 1, n});
        }
        const size_t at = w.beginFull("stsc", 0, 0);
        w.u32((uint32_t)ent.size());
        for (const auto& e : ent) { w.u32(e.firstChunk); w.u32(e.perChunk); w.u32(1); }
        w.end(at);
    }

    // stsz：全等只写一个样本大小
    {
        bool uniform = !t.samples.empty();
        for (const auto& s : t.samples) {
            if (s.size != t.samples[0].size) { uniform = false; break; }
        }
        const size_t at = w.beginFull("stsz", 0, 0);
        w.u32(uniform ? t.samples[0].size : 0);
        w.u32((uint32_t)t.samples.size());
        if (!uniform) for (const auto& s : t.samples) w.u32(s.size);
        w.end(at);
    }

    // stco / co64
    {
        const size_t at = w.beginFull(co64 ? "co64" : "stco", 0, 0);
        w.u32((uint32_t)chunkOff.size());
        for (uint64_t o : chunkOff) {
            if (co64) w.u64(o);
            else w.u32((uint32_t)o);
        }
        w.end(at);
    }

    w.end(stbl);
}

struct BuildArgs {
    const std::vector<Track>* tracks = nullptr;
    const std::vector<uint64_t>* vOff = nullptr;
    const std::vector<uint64_t>* aOff = nullptr;
    uint64_t vDur = 0;
    uint64_t aDur = 0;
    uint64_t movieDur = 0;
    bool co64 = false;
};

std::vector<uint8_t> buildMoov(const BuildArgs& a) {
    Writer w;
    const size_t moov = w.begin("moov");

    {
        const size_t at = w.beginFull("mvhd", 0, 0);
        w.u32(0);
        w.u32(0);
        w.u32(1000);
        w.u32((uint32_t)a.movieDur);
        w.u32(0x00010000);       // rate 1.0
        w.u16(0x0100);           // volume 1.0
        w.zeros(10);
        w.matrixUnit();
        w.zeros(24);
        w.u32((uint32_t)a.tracks->size() + 1);   // next_track_ID
        w.end(at);
    }

    for (const auto& t : *a.tracks) {
        const size_t trak = w.begin("trak");

        // tkhd：原样保留，只回填 duration
        {
            std::vector<uint8_t> box = t.tkhd;
            const uint64_t dur = t.isAudio ? a.aDur : a.vDur;
            setDuration(box, tkhdDurationOffset(box), dur);
            w.bytes(box);
        }

        // edts/elst：用首样本的 composition offset 把 B 帧的 CTS 拉回 0
        {
            const uint64_t segDur = t.isAudio ? a.aDur : a.vDur;
            const size_t edts = w.begin("edts");
            const size_t elst = w.beginFull("elst", 0, 0);
            w.u32(1);
            w.u32((uint32_t)segDur);
            w.u32(t.firstCto());     // media_time
            w.u32(0x00010000);       // rate 1.0
            w.end(elst);
            w.end(edts);
        }

        const size_t mdia = w.begin("mdia");

        // mdhd：原样保留，只回填 duration
        {
            std::vector<uint8_t> box = t.mdhd;
            setDuration(box, mdhdDurationOffset(box), t.mediaDur);
            w.bytes(box);
        }

        w.bytes(t.hdlr);

        const size_t minf = w.begin("minf");
        if (t.isAudio) {
            const size_t smhd = w.beginFull("smhd", 0, 0);
            w.u16(0);
            w.u16(0);
            w.end(smhd);
        } else {
            const size_t vmhd = w.beginFull("vmhd", 0, 1);
            w.u16(0); w.u16(0); w.u16(0); w.u16(0);
            w.end(vmhd);
        }

        if (!t.dinf.empty()) {
            w.bytes(t.dinf);
        } else {
            const size_t dinf = w.begin("dinf");
            const size_t dref = w.beginFull("dref", 0, 0);
            w.u32(1);
            const size_t url = w.beginFull("url ", 0, 1);
            w.end(url);
            w.end(dref);
            w.end(dinf);
        }

        writeStbl(w, t, t.isAudio ? *a.aOff : *a.vOff, a.co64);

        w.end(minf);
        w.end(mdia);
        w.end(trak);
    }

    w.end(moov);
    return std::move(w.buf);
}

// ------------------------------------------------------------------ 写盘

struct FileWriter {
    HANDLE h = INVALID_HANDLE_VALUE;
    uint64_t written = 0;
    bool bad = false;

    bool open(const std::wstring& path) {
        h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
        return h != INVALID_HANDLE_VALUE;
    }
    void close() {
        if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); h = INVALID_HANDLE_VALUE; }
    }
    bool write(const void* p, size_t n) {
        if (bad) return false;
        const uint8_t* q = (const uint8_t*)p;
        while (n > 0) {
            const DWORD len = (n > 0x40000000u) ? 0x40000000u : (DWORD)n;
            DWORD done = 0;
            if (!WriteFile(h, q, len, &done, nullptr) || done == 0) {
                bad = true;
                return false;
            }
            q += done;
            n -= done;
            written += done;
        }
        return true;
    }
};

} // namespace

// ------------------------------------------------------------------ 对外入口

RemuxReport remuxFragmentedMp4(const std::wstring& videoM4s,
                               const std::wstring& audioM4s,
                               const std::wstring& outMp4,
                               std::function<void(double)> onPercent,
                               const CancelCheck& cancel) {
    RemuxReport rep;

    MappedFile vf;
    if (!vf.open(videoM4s)) {
        rep.error = "cannot open video m4s: " + std::to_string(GetLastError());
        return rep;
    }
    MappedFile af;
    const bool hasAudio = !audioM4s.empty() && af.open(audioM4s);

    Track vt, at;
    {
        std::string err;
        if (!loadFragmentTrack(vf, vt, false, &err)) {
            rep.error = "video: " + err;
            return rep;
        }
        if (hasAudio) {
            std::string aerr;
            if (loadFragmentTrack(af, at, true, &aerr)) {
                // 成功
            } else {
                at = Track{};      // 音频坏了就只出视频
            }
        }
    }
    const bool audioOk = hasAudio && !at.samples.empty();

    // ---- 时长
    const uint32_t movTs = 1000;
    const uint64_t vDur = vt.durInMovie(movTs);
    const uint64_t aDur = audioOk ? at.durInMovie(movTs) : 0;
    const uint64_t movieDur = (aDur > vDur) ? aDur : vDur;
    if (movieDur == 0) {
        rep.error = "zero duration";
        return rep;
    }

    // ---- ftyp
    std::vector<uint8_t> ftyp;
    {
        Writer w;
        const size_t at0 = w.begin("ftyp");
        for (int i = 0; i < 4; ++i) w.u8((uint8_t)"isom"[i]);
        w.u32(0x200);
        for (const char* c : {"isom", "iso2", "mp41"})
            for (int i = 0; i < 4; ++i) w.u8((uint8_t)c[i]);
        w.end(at0);
        ftyp = std::move(w.buf);
    }

    // ---- 数据量
    uint64_t dataTotal = 0;
    for (const auto& s : vt.samples) dataTotal += s.size;
    if (audioOk) for (const auto& s : at.samples) dataTotal += s.size;
    if (dataTotal == 0) {
        rep.error = "no payload bytes";
        return rep;
    }
    const bool mdat64 = (dataTotal + 8ull) > 0xFFFFFFFFull;
    const uint64_t mdatHdr = mdat64 ? 16ull : 8ull;

    // ---- 轨道表
    std::vector<Track> tracks;
    tracks.push_back(vt);
    if (audioOk) tracks.push_back(at);

    const size_t vc = vt.chunkCount.size();
    const size_t ac = audioOk ? at.chunkCount.size() : 0;

    // 每块字节数（一次遍历算完，避免后面 O(n^2)）
    std::vector<uint64_t> vChunkBytes(vc, 0), aChunkBytes(ac, 0);
    {
        size_t k = 0;
        for (size_t c = 0; c < vc; ++c)
            for (uint32_t i = 0; i < vt.chunkCount[c] && k < vt.samples.size(); ++i)
                vChunkBytes[c] += vt.samples[k++].size;
        k = 0;
        for (size_t c = 0; c < ac; ++c)
            for (uint32_t i = 0; i < at.chunkCount[c] && k < at.samples.size(); ++i)
                aChunkBytes[c] += at.samples[k++].size;
    }

    // ---- 第一次：量 moov 尺寸（偏移填 0，尺寸与真实值无关）
    BuildArgs args;
    std::vector<uint64_t> vOff(vc, 0), aOff(ac, 0);
    args.tracks = &tracks;
    args.vOff = &vOff;
    args.aOff = &aOff;
    args.vDur = vDur;
    args.aDur = aDur;
    args.movieDur = movieDur;
    args.co64 = false;

    std::vector<uint8_t> moov = buildMoov(args);
    const uint64_t dataStart32 = (uint64_t)ftyp.size() + (uint64_t)moov.size() + mdatHdr;
    if (dataStart32 + dataTotal > 0xFFFFFFFFull) {
        args.co64 = true;
        moov = buildMoov(args);
    }
    const uint64_t dataStart = (uint64_t)ftyp.size() + (uint64_t)moov.size() + mdatHdr;

    // ---- 铺数据：模拟一遍布局，记下每块的真实偏移
    {
        uint64_t cur = dataStart;
        size_t vi = 0, ai = 0;
        while (vi < vc || ai < ac) {
            if (vi < vc) { vOff[vi] = cur; cur += vChunkBytes[vi]; vi++; }
            if (ai < ac) { aOff[ai] = cur; cur += aChunkBytes[ai]; ai++; }
        }
        if (cur - dataStart != dataTotal) {
            rep.error = "internal: layout size mismatch";
            return rep;
        }
    }

    // 第二次：带真实偏移重建 moov（两份尺寸必须一致，否则偏移全错）
    moov = buildMoov(args);
    if ((uint64_t)ftyp.size() + (uint64_t)moov.size() + mdatHdr != dataStart) {
        rep.error = "internal: moov size unstable";
        return rep;
    }

    // ---- 写文件
    FileWriter fw;
    if (!fw.open(outMp4)) {
        rep.error = "cannot create output: " + std::to_string(GetLastError());
        return rep;
    }
    if (!fw.write(ftyp.data(), ftyp.size()) || !fw.write(moov.data(), moov.size())) {
        fw.close();
        rep.error = "write failed (header)";
        return rep;
    }
    {
        uint8_t hdr[16];
        const uint32_t tp = fourcc("mdat");
        if (mdat64) {
            hdr[0] = 0; hdr[1] = 0; hdr[2] = 0; hdr[3] = 1;
            const uint64_t big = dataTotal + 16;
            for (int i = 0; i < 8; ++i) hdr[4 + i] = (uint8_t)(big >> (56 - i * 8));
            hdr[12] = (uint8_t)(tp >> 24); hdr[13] = (uint8_t)(tp >> 16);
            hdr[14] = (uint8_t)(tp >> 8);  hdr[15] = (uint8_t)tp;
        } else {
            const uint32_t sz = (uint32_t)(dataTotal + 8);
            hdr[0] = (uint8_t)(sz >> 24); hdr[1] = (uint8_t)(sz >> 16);
            hdr[2] = (uint8_t)(sz >> 8);  hdr[3] = (uint8_t)sz;
            hdr[4] = (uint8_t)(tp >> 24); hdr[5] = (uint8_t)(tp >> 16);
            hdr[6] = (uint8_t)(tp >> 8);  hdr[7] = (uint8_t)tp;
        }
        if (!fw.write(hdr, (size_t)mdatHdr)) {
            fw.close();
            rep.error = "write failed (mdat header)";
            return rep;
        }
    }

    double lastPct = -1.0;
    auto tick = [&](uint64_t done) {
        if (!onPercent) return;
        const double p = (double)done * 100.0 / (double)dataTotal;
        if (lastPct < 0.0 || p - lastPct >= 0.5 || p >= 100.0) {
            lastPct = p;
            onPercent(p);
        }
    };
    tick(0);

    uint64_t doneBytes = 0;
    bool canceled = false;
    {
        size_t vi = 0, ai = 0;
        size_t vSample = 0, aSample = 0;

        auto pump = [&](const MappedFile& src, Track& tr, size_t& idx, uint32_t count) -> bool {
            for (uint32_t i = 0; i < count && idx < tr.samples.size(); ++i) {
                // 取消：每 64 个样本查一次（样本很小，逐样本查原子变量没必要）
                if (cancel && (i & 63u) == 0u && cancel()) { canceled = true; return false; }
                const Sample& s = tr.samples[idx++];
                // 越界保护：分片指向文件外说明解析错了，宁可报错也别崩
                if (s.srcOff + s.size > src.size) return false;
                if (!fw.write(src.data + s.srcOff, s.size)) return false;
                doneBytes += s.size;
                tick(doneBytes);
            }
            return true;
        };

        while (vi < vc || ai < ac) {
            if (vi < vc) {
                if (!pump(vf, vt, vSample, vt.chunkCount[vi])) {
                    rep.outBytes = (int64_t)fw.written;
                    fw.close();
                    rep.error = canceled ? "canceled" : "write failed (video data)";
                    return rep;
                }
                vi++;
            }
            if (ai < ac) {
                if (!pump(af, at, aSample, at.chunkCount[ai])) {
                    rep.outBytes = (int64_t)fw.written;
                    fw.close();
                    rep.error = canceled ? "canceled" : "write failed (audio data)";
                    return rep;
                }
                ai++;
            }
        }
        if (vSample != vt.samples.size() || (audioOk && aSample != at.samples.size())) {
            fw.close();
            rep.error = "internal: sample count mismatch";
            return rep;
        }
    }

    rep.outBytes = (int64_t)fw.written;
    fw.close();
    tick(dataTotal);

    rep.ok = true;
    rep.videoSamples = (int64_t)vt.samples.size();
    rep.audioSamples = audioOk ? (int64_t)at.samples.size() : 0;
    rep.durationSec = (double)movieDur / 1000.0;
    return rep;
}

} // namespace bd
