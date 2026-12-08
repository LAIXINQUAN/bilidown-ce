// 临时验收程序：不参与正式构建，只在真实网络流量上验证 libcurl 重写后的
// httpPerform 与 downloader.cpp 里拉取式 HttpConn（分片 / 续传 / 取消）。
//
// multiPartDownload 落在 downloader.cpp 的匿名命名空间里（file-static），
// 所以这里直接把 downloader.cpp 当实现文件 include 进来编成一个 TU——
// 这样同一个 TU 内部就能直接调它，不用为测试改生产代码的可见性。
// 因此编译时**不要**再把 src/dl/downloader.cpp 单列进源文件表，否则重复定义。
#include "core/http.h"
#include "dl/downloader.h"

#include "E:/bilidown-native/src/dl/downloader.cpp"

#include <chrono>
#include <cstdio>
#include <thread>

static int fail = 0;
static void chk(bool ok, const char* name, const char* detail = "") {
    std::printf("%s %-34s %s\n", ok ? "[ OK ]" : "[FAIL]", name, detail);
    if (!ok) fail++;
}

static double nowMsD() {
    using namespace std::chrono;
    return (double)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

static int64_t fileSize(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa)) return -1;
    return ((int64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
}

int main() {
    const std::wstring outDir = L"E:\\Temp\\dl-test";
    CreateDirectoryW(outDir.c_str(), nullptr);

    // ---------- 1) GET JSON（gzip 由 libcurl 自动解压） ----------
    {
        bd::HttpResponse r = bd::httpGet("https://api.bilibili.com/x/web-interface/nav");
        std::printf("     status=%d len=%zu enc=%s err=%s\n", r.status, r.body.size(),
                    r.headerValue("content-encoding").c_str(), r.error.c_str());
        chk(r.status == 200 && !r.body.empty(), "httpGet json body");
        chk(r.body.rfind("{\"code\":", 0) == 0, "json starts with code");
        chk(r.body.size() < 2 || !(r.body[0] == '\x1f' && (unsigned char)r.body[1] == 0x8b),
            "gzip inflated (no magic)");
    }

    // ---------- 2) 重定向跟随 ----------
    {
        bd::HttpRequest q;
        q.url = "https://b23.tv/BV1GJ411x7h7";
        q.followRedirect = true;
        bd::HttpResponse r = bd::httpPerform(q);
        std::printf("     finalUrl=%s status=%d\n", r.finalUrl.c_str(), r.status);
        chk(r.status > 0 && !r.finalUrl.empty(), "redirect followed");
        chk(r.finalUrl.find("b23.tv") == std::string::npos, "finalUrl is not short link");
    }

    const std::string small =
        "https://mirrors.tuna.tsinghua.edu.cn/ubuntu-releases/24.04/SHA256SUMS";
    const std::string big =
        "https://mirrors.tuna.tsinghua.edu.cn/ubuntu-releases/24.04/ubuntu-24.04.3-live-server-amd64.iso.zsync";

    // 真实下载总要带 UA：tuna 对裸 curl 的整包 GET 直接 403，带 Range 的反而放行，
    // 所以不补 UA 会把「服务器拒绝」误读成下载器坏了。
    const std::vector<std::pair<std::string, std::string>> baseHdrs = {{"User-Agent", "bilidown-native/1.0"}};

    // ---------- 3) 单连接下载（200 整包路径） ----------
    {
        const std::wstring f = outDir + L"\\a.bin";
        DeleteFileW(f.c_str());
        std::string err;
        std::vector<std::pair<std::string, std::string>> hdrs = baseHdrs;
        double t0 = nowMsD();
        bool ok = bd::httpDownloadToFile(small, f, hdrs, nullptr,
            [](int64_t, int64_t, int64_t) {}, &err);
        std::printf("     single: ok=%d size=%lld in %.1fs err=%s\n", ok ? 1 : 0,
                    (long long)fileSize(f), (nowMsD() - t0) / 1000.0, err.c_str());
        chk(ok && fileSize(f) > 0, "single download");
    }

    // ---------- 4) 断点续传：截半再下 ----------
    {
        const std::wstring f = outDir + L"\\a.bin";
        const int64_t full = fileSize(f);
        HANDLE h = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        LARGE_INTEGER li; li.QuadPart = full / 2;
        SetFilePointerEx(h, li, nullptr, FILE_BEGIN);
        SetEndOfFile(h);
        CloseHandle(h);

        std::string err;
        std::vector<std::pair<std::string, std::string>> hdrs = baseHdrs;
        bool ok = bd::httpDownloadToFile(small, f, hdrs, nullptr,
            [](int64_t, int64_t, int64_t) {}, &err);
        std::printf("     resume: from=%lld -> ok=%d size=%lld err=%s\n", (long long)(full / 2),
                    ok ? 1 : 0, (long long)fileSize(f), err.c_str());
        chk(ok && fileSize(f) == full, "resume completed to full size");
    }

    // ---------- 5) Range 探测 ----------
    {
        std::vector<std::pair<std::string, std::string>> hdrs = baseHdrs;
        auto pr = bd::probeRemote(big, hdrs);
        std::printf("     probe: total=%lld rangeOk=%d\n", (long long)pr.total, pr.rangeOk ? 1 : 0);
        chk(pr.total > 0 && pr.rangeOk, "probe range support");
    }

    // ---------- 6) 多分片下载（拉取式 HttpConn） ----------
    {
        const std::wstring f = outDir + L"\\multi.bin";
        DeleteFileW(f.c_str());
        std::string err;
        std::vector<std::pair<std::string, std::string>> hdrs = baseHdrs;
        double t0 = nowMsD();
        bool ok = bd::multiPartDownload(big, f, hdrs, 4, nullptr,
            [](int64_t, int64_t, int64_t) {}, &err);
        std::printf("     multi: ok=%d size=%lld in %.1fs err=%s\n", ok ? 1 : 0,
                    (long long)fileSize(f), (nowMsD() - t0) / 1000.0, err.c_str());
        chk(ok && fileSize(f) > 0, "multipart download");
    }

    // ---------- 7) 取消 ----------
    // 取消必须在传输**中途**触发才有意义。早先这里用一个固定 1500ms 的
    // 定时线程去置标志，结果是竞态：同一个文件快的时候 0.9s 就下完了，
    // 取消不但没测到中断，反而把「下载成功」当成了失败。
    // 改成由进度回调触发：收到第一块数据就置位，和网络速度无关，
    // 而且恰好落在真正的传输过程中。
    {
        const std::wstring f = outDir + L"\\cancel.bin";
        DeleteFileW(f.c_str());
        std::string err;
        std::vector<std::pair<std::string, std::string>> hdrs = baseHdrs;
        std::atomic<bool> cancel{false};
        std::atomic<int64_t> seen{0};
        double t0 = nowMsD();
        bool ok = bd::multiPartDownload(big, f, hdrs, 4, &cancel,
            [&](int64_t recv, int64_t, int64_t) {
                seen = recv;
                if (recv > 0) cancel = true;   // 一有数据就喊停
            }, &err);
        const double dt = (nowMsD() - t0) / 1000.0;
        std::printf("     cancel: ok=%d in %.1fs seen=%lld err=%s\n",
                    ok ? 1 : 0, dt, (long long)seen.load(), err.c_str());
        // 只有真收到过数据才说明「中断」这个语义被走到了。
        chk(seen.load() > 0, "cancel saw data before aborting");
        chk(!ok, "cancel aborts download");
        chk(dt < 10.0, "cancel returns promptly");
    }

    std::printf("\n%s (%d failures)\n", fail ? "NETTEST FAILED" : "NETTEST PASSED", fail);
    return fail ? 1 : 0;
}
