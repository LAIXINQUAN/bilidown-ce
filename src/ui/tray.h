#pragma once
#include "core/base.h"

#include <shellapi.h>   // NOTIFYICONDATAW

namespace bd {

// 托盘回调消息：lp != 0 表示这是托盘鼠标事件（lp 里是 WM_RBUTTONUP 之类），
// lp == 0 表示菜单命令回投（wp 是命令 id）。
constexpr UINT kTrayMsg = WM_APP + 2;

// 系统托盘：图标 + 右键菜单 + 悬停提示
class Tray {
public:
    static Tray& get();

    bool install(HWND owner, HINSTANCE hinst);   // 建图标 + 菜单
    void remove();
    void showBalloon(const std::wstring& title, const std::wstring& text);  // 可选
    void setTip(const std::wstring& tip);        // 悬停提示（≤ 63 字符）
    bool installed() const { return installed_; }

    // 托盘鼠标事件：由窗口过程在收到 kTrayMsg 且 lp != 0 时调用。
    // 这里只 PostMessage 回窗口过程，不直接调 Shell（避免重入）。
    void handleNotify(HWND owner, LPARAM lp);

private:
    Tray() = default;
    void popupMenu(HWND owner);

    NOTIFYICONDATAW nid_{};
    bool      installed_ = false;
    HWND      owner_ = nullptr;
    HINSTANCE hinst_ = nullptr;
};

} // namespace bd
