// 更新源解析的独立测试。它只做一件事：真的走一遍 checkUpdate()，把
// 解析结果原样打出来。
//
// 为什么要单开一个 exe：飞书页面的解析链路（去 meta → 还原 JSON 转义 →
// 抠标记 → 压成一行）每一步都可能在真实页面上出岔子，光看代码看不出来。
// 之前 bd-notes 在页面上写的是 1.0.3 的旧文案，程序却没人发现，就是因为
// 没有任何东西真的去读过那一页。
//
// 用法：
//   updatetest.exe                走默认两源（飞书 → version.json）
//   updatetest.exe <feedUrl>      只走指定的源

#include "core/update.h"
#include "core/log.h"
#include "core/version.h"

#include <cstdio>
#include <string>

int main(int argc, char** argv) {
    bd::logOpen(L"updatetest.log");

    const std::string feed = argc > 1 ? argv[1] : std::string();
    std::printf("current      = %s\n", BD_VERSION);
    std::printf("feed         = %s\n", feed.empty() ? "(default: feishu -> version.json)" : feed.c_str());

    bd::UpdateInfo info = bd::checkUpdate(feed);

    std::printf("ok           = %d\n", info.ok ? 1 : 0);
    std::printf("source       = %s\n", info.source.empty() ? "(none)" : info.source.c_str());
    std::printf("serverVersion= %s\n", info.serverVersion.empty() ? "(none)" : info.serverVersion.c_str());
    std::printf("newer        = %d\n", info.newerThan(BD_VERSION) ? 1 : 0);
    std::printf("url          = %s\n", info.url.empty() ? "(none)" : info.url.c_str());
    std::printf("ffmpegUrl    = %s\n", info.ffmpegUrl.empty() ? "(none)" : info.ffmpegUrl.c_str());
    std::printf("notes        = %s\n", info.notes.empty() ? "(none)" : info.notes.c_str());
    std::printf("notes bytes  = %zu\n", info.notes.size());
    if (!info.error.empty()) std::printf("error        = %s\n", info.error.c_str());

    bd::logClose();

    // 判定：版本号必须解析出来，且 notes 不能是兜底文案
    if (!info.ok || info.serverVersion.empty()) return 1;
    if (info.notes.empty() || info.notes == "飞书公告：有新版本" ||
        info.notes == "有新版本可用")
        return 2;

    // oneLine() 的上限是 160 字节，超了会截断并补个省略号。文案本身不该
    // 顶到那个上限——顶到了说明页面上写得太长，用户看到的是半句话。
    // 这条是给「说明写到一半没了」上的锁。
    if (info.notes.find("…") != std::string::npos) {
        std::printf("\n[FAIL] notes 被截断了（%zu 字节，上限 160），页面上那段话要写短些\n",
                    info.notes.size());
        return 3;
    }
    return 0;
}
