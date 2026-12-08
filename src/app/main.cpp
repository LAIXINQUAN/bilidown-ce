#include "core/base.h"
#include "core/version.h"
#include "core/settings.h"
#include "core/log.h"
#include "core/crash.h"
#include "core/str.h"
#include "core/md5.h"
#include "core/json.h"
#include "core/qr.h"
#include "core/qrdecode.h"
#include "bili/wbi.h"
#include "core/update.h"
#include "dl/ffmpeg.h"
#include "ui/shell.h"

#include <objbase.h>
#include <shellscalingapi.h>
#include <shobjidl.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <thread>

static int runSelfTest();

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE, LPWSTR lpCmdLine, int nCmdShow) {
    // 尽早装崩溃处理器：静态初始化器已经装过一次（crash.cpp 末尾），
    // 这里显式再来一次是幂等的，好处是启动顺序可控 —— 后面无论哪一步炸
    // 都能留下报告，而不是只有 "进程消失了"。
    bd::crashInstall();

    if (lpCmdLine && bd::containsW(lpCmdLine, L"--selftest")) return runSelfTest();

    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"bilidown-native-single-instance");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND existing = FindWindowW(BD_WNDCLASS, nullptr)) {
            ShowWindow(existing, SW_RESTORE);
            SetForegroundWindow(existing);
        }
        CloseHandle(mutex);
        return 0;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    SetCurrentProcessExplicitAppUserModelID(BD_APP_ID);

    auto& cfg = bd::Settings::get();
    // 先开日志再读配置，否则 settings.cpp 里的 loaded/parse failed 诊断全丢
    bd::logOpen(bd::appDataDir() + L"\\bilidown.log");
    cfg.load(bd::appDataDir());
    bd::logf("=== bilidown-native start, ver %s ===", BD_VERSION);

    bd::Shell& shell = bd::Shell::get();
    int rc = 1;
    if (!shell.create(hinst, nCmdShow)) {
        bd::logf("FATAL: shell.create failed");
        MessageBoxW(nullptr, L"创建窗口失败。", L"bilidown", MB_ICONERROR);
    } else {
        rc = shell.run();
        shell.shutdown();
    }

    bd::logf("=== exit %d ===", rc);
    bd::logClose();
    CoUninitialize();
    if (mutex) { ReleaseMutex(mutex); CloseHandle(mutex); }
    return rc;
}

static int runSelfTest() {
    int fail = 0;
    auto chk = [&](bool ok, const char* name) {
        std::printf("%s %s\n", ok ? "[ OK ]" : "[FAIL]", name);
        if (!ok) fail++;
    };

    chk(bd::md5Hex("") == "d41d8cd98f00b204e9800998ecf8427e", "md5 empty");
    chk(bd::md5Hex("abc") == "900150983cd24fb0d6963f7d28e17f72", "md5 abc");
    chk(bd::urlEncode("a b") == "a%20b", "urlEncode space");
    chk(bd::queryEncode({{"b","2"},{"a","1"}}) == "a=1&b=2", "queryEncode sorted");
    chk(bd::contains(bd::humanSize(1234567), "MB"), "humanSize");
    chk(bd::getMixinKey("7cd084941338484aae1ad9425b84077c4932caff0ff746eab6f01bf08b70ac45")
        == "ea1db124af3c7062474693fa704f4ff8", "getMixinKey");
    chk(bd::wbiSign({{"aid","123"},{"cid","456"}}, "ea1db124af3c7062474693fa704f4ff8", 1796130378)
        == "aid=123&cid=456&wts=1796130378&w_rid=e96c053f6ef222873f3dcf3b86878541", "wbiSign");

    auto j = bd::JsonValue::parse("{\"code\":0,\"data\":{\"n\":42,\"s\":\"中文\"}}");
    chk(j && j->intPath("data.n") == 42, "json parse int");
    chk(j && j->strPath("data.s") == "中文", "json parse utf8");

    // 换到 nlohmann 之后最容易退回的几条语义，全部钉死在自测里：
    // 成员顺序、大整数不得变成浮点形式、中文不得转 \u、数组下标路径。
    {
        auto o = bd::JsonValue::makeObject();
        o->set("z", (int64_t)1);
        o->set("a", (int64_t)2);
        o->set("m", std::string("中文"));
        o->set("big", (int64_t)9007199254740993LL);  // 2^53+1，超出精确整数范围
        auto arr = bd::JsonValue::makeArray();
        arr->push(bd::JsonValue::makeNumber(7));
        o->set("list", arr);

        const std::string text = o->dump(2);
        chk(text.find("\"z\"") < text.find("\"a\"") && text.find("\"a\"") < text.find("\"m\""),
            "json dump keeps insertion order");
        chk(text.find("中文") != std::string::npos && text.find("\\u") == std::string::npos,
            "json dump keeps utf8");
        chk(text.find("\"z\": 1") != std::string::npos, "json dump int as int");
        chk(o->intPath("list.0") == 7, "json path by index");

        // 非有限值必须降级成 null：JSON 里没有 NaN/Inf 的字面量。
        chk(bd::JsonValue::makeNumber(std::nan(""))->dump() == "null", "json dump nan as null");
        // 空容器不能省成 null。
        chk(bd::JsonValue::makeArray()->dump() == "[]", "json dump empty array");
        // 标量转义：引号与换行，且不留下多余的包裹引号。
        chk(bd::jsonEscape("a\"b\nc") == "a\\\"b\\nc", "jsonEscape");
        // 顶层值后面还有内容必须拒绝，否则第二个响应会被悄悄吞掉。
        chk(bd::JsonValue::parse("{\"a\":1}{\"b\":2}") == nullptr, "json reject trailing");
    }
    chk(bd::sanitizeFileName("a/b:c*d?e\"f<g>h|i") == "abcdefghi", "sanitize");

    // 二维码往返：生成侧是 qrcodegen，解回侧是 quirc —— 两个独立实现。
    // 只有在 quirc 真能读回来时，才说明伴生二维码不是「自认为画对了」。
    // 覆盖三种最容易出错的输入：纯 ASCII URL、UTF-8 中文、接近版本容量上限。
    {
        auto rt = [&](const std::string& label, const std::string& s) {
            std::string back;
            const bool ok = bd::qrRoundTrip(s, &back);
            chk(ok && back == s, label.c_str());
            if (!ok) std::printf("     qr %s: decode 失败\n", label.c_str());
            else if (back != s) std::printf("     qr %s: 内容不符 (%zu 字节 -> %zu 字节)\n",
                                            label.c_str(), s.size(), back.size());
        };
        rt("qr roundtrip url", "https://www.bilibili.com/video/BV1GJ411x7h7");
        rt("qr roundtrip utf8", "弹幕已保存 · 137649199");
        rt("qr roundtrip long", std::string(200, 'A'));

        // 超过版本 10 的容量必须干净地失败，而不是截断成一张扫不出来的图。
        int size = 0, ver = 0;
        std::vector<uint8_t> mod;
        chk(!bd::qrMatrix(std::string(4000, 'A'), size, mod, ver), "qr reject oversized");

        // PNG 打包这一层 quirc 管不到（它只吃灰度缓冲）。留一个外部校验入口：
        // 设了 BD_QR_PNG 就真写一张图出去，供外部工具核对像素几何。
        if (const char* out = std::getenv("BD_QR_PNG")) {
            const std::wstring w(out, out + std::strlen(out));
            chk(bd::qrSavePng("https://www.bilibili.com/video/BV1GJ411x7h7", w), "qr save png");
            std::printf("     qr png -> %s\n", out);
        }
    }

    // 取消通道自测：混流/转码全是子进程在干活，所以「点叉能停下」等于
    // 「子进程被 TerminateProcess 干掉」。跑什么程序无关紧要，用 ping 占位，
    // 省得自测依赖 ffmpeg 是否装好。
    // runProcess 取消时返回 -2（ffmpeg.cpp 里的 kExitCanceled）。
    {
        std::atomic<bool> flag{false};
        std::thread killer([&flag] {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            flag.store(true);
        });
        const ULONGLONG t0 = GetTickCount64();
        const int rc = bd::runProcess(L"ping.exe -n 30 127.0.0.1", nullptr, 0,
                                      [&flag] { return flag.load(); });
        const ULONGLONG dt = GetTickCount64() - t0;
        killer.join();
        // ping 30 次要 ~29 秒；能在 3 秒内带着 -2 返回，说明真被杀掉了。
        chk(rc == -2 && dt < 3000, "runProcess cancel");
        if (rc != -2 || dt >= 3000)
            std::printf("     runProcess cancel: rc=%d elapsed=%llums\n", rc,
                        (unsigned long long)dt);
    }

    auto ff = bd::locateFFmpeg();
    std::printf("     ffmpeg: %s  ver=%s\n", ff.found ? "found" : "missing", ff.version.c_str());

    // 更新源自测：BD_UPDATE_TEST=http://... 时把那个地址当自定义源跑一遍。
    // 用来验证飞书页面标记 / version.json 两种解析路径，不需要真的连通外网。
    if (const char* probe = std::getenv("BD_UPDATE_TEST")) {
        auto u = bd::checkUpdate(probe);
        std::printf("     update ok=%d src=%s online=%s notes=%s err=%s\n", u.ok ? 1 : 0,
                    u.source.c_str(), u.serverVersion.c_str(), u.notes.c_str(), u.error.c_str());
        std::printf("     update url=%s\n", u.url.c_str());
        chk(u.ok, "update feed parsed");
        chk(!u.url.empty() && u.url.find(' ') == std::string::npos, "update url clean");
    }

    std::printf("\n%s (%d failures)\n", fail ? "SELFTEST FAILED" : "SELFTEST PASSED", fail);
    return fail ? 1 : 0;
}