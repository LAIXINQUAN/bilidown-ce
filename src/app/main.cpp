#include "core/base.h"
#include "core/version.h"
#include "core/settings.h"
#include "core/log.h"
#include "core/crash.h"
#include "core/str.h"
#include "core/md5.h"
#include "core/json.h"
#include "bili/wbi.h"
#include "core/update.h"
#include "dl/ffmpeg.h"
#include "ui/shell.h"

#include <objbase.h>
#include <shellscalingapi.h>
#include <shobjidl.h>
#include <cstdio>
#include <cstdlib>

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
    chk(bd::sanitizeFileName("a/b:c*d?e\"f<g>h|i") == "abcdefghi", "sanitize");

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