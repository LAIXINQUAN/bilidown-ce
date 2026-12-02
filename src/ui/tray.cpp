// ui/tray.cpp —— 系统托盘（NOTIFYICONDATAW + Shell_NotifyIconW）
//
// 约定：
//  * 托盘鼠标事件与菜单命令都走同一个消息 kTrayMsg（= WM_APP + 2）：
//      lp != 0 → 托盘鼠标事件（lp 是 WM_RBUTTONUP / WM_LBUTTONDBLCLK ...）
//      lp == 0 → 菜单命令（wp 是命令 id）
//  * 菜单选中后**不直接调 Shell**，只 PostMessage 回窗口过程，避免 UI 重入。
#include "ui/tray.h"
#include "core/log.h"
#include "core/str.h"

#include <shellapi.h>
#include <windowsx.h>
#include <cwchar>

namespace bd {

namespace {
constexpr UINT kCmdShow  = 1;
constexpr UINT kCmdAbout = 2;
constexpr UINT kCmdQuit  = 3;
} // namespace

Tray& Tray::get() { static Tray t; return t; }

bool Tray::install(HWND owner, HINSTANCE hinst) {
    if (installed_) return true;
    if (!owner) { logf("[tray] install failed: null owner"); return false; }

    owner_ = owner;
    hinst_ = hinst;

    HICON icon = LoadIconW(hinst, L"IDI_APP");
    const char* iconSrc = "IDI_APP";
    if (!icon) {
        icon = LoadIconW(nullptr, IDI_APPLICATION);
        iconSrc = "IDI_APPLICATION";
    }

    nid_ = NOTIFYICONDATAW{};
    nid_.cbSize           = sizeof(nid_);
    nid_.hWnd             = owner_;
    nid_.uID              = 1;
    nid_.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid_.uCallbackMessage = kTrayMsg;
    nid_.hIcon            = icon;
    wcsncpy_s(nid_.szTip, L"bilidown-ce", _TRUNCATE);

    if (!Shell_NotifyIconW(NIM_ADD, &nid_)) {
        DWORD e = GetLastError();
        logf("[tray] install failed: NIM_ADD err=%lu", e);
        nid_ = NOTIFYICONDATAW{};
        owner_ = nullptr;
        hinst_ = nullptr;
        return false;
    }

    installed_ = true;
    logf("[tray] install ok icon=%s hwnd=%p msg=%u", iconSrc, (void*)owner_, (unsigned)kTrayMsg);
    return true;
}

void Tray::remove() {
    if (!installed_) return;
    if (Shell_NotifyIconW(NIM_DELETE, &nid_)) {
        logf("[tray] remove ok");
    } else {
        logf("[tray] remove failed err=%lu", GetLastError());
    }
    installed_ = false;
    nid_ = NOTIFYICONDATAW{};
    owner_ = nullptr;
    hinst_ = nullptr;
}

void Tray::showBalloon(const std::wstring& title, const std::wstring& text) {
    if (!installed_) return;
    nid_.uFlags |= NIF_INFO;
    wcsncpy_s(nid_.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(nid_.szInfo, text.c_str(), _TRUNCATE);
    nid_.dwInfoFlags = NIIF_NONE;
    if (Shell_NotifyIconW(NIM_MODIFY, &nid_)) {
        logf("[tray] balloon ok title=%s", ws2u8(title).c_str());
    } else {
        logf("[tray] balloon failed err=%lu", GetLastError());
    }
    nid_.uFlags &= ~NIF_INFO;
}

void Tray::setTip(const std::wstring& tip) {
    if (!installed_) return;
    // 63 字符上限（szTip 是 64 个 wchar_t，含结束符）
    std::wstring t = tip.size() > 63 ? tip.substr(0, 63) : tip;
    wcsncpy_s(nid_.szTip, t.c_str(), _TRUNCATE);
    nid_.uFlags |= NIF_TIP;
    if (Shell_NotifyIconW(NIM_MODIFY, &nid_)) {
        logf("[tray] tip ok text=%s", ws2u8(t).c_str());
    } else {
        logf("[tray] tip failed err=%lu", GetLastError());
    }
    nid_.uFlags &= ~NIF_TIP;
}

void Tray::popupMenu(HWND owner) {
    HMENU menu = CreatePopupMenu();
    if (!menu) { logf("[tray] CreatePopupMenu failed err=%lu", GetLastError()); return; }

    AppendMenuW(menu, MF_STRING, kCmdShow,  L"显示主界面");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdAbout, L"关于");
    AppendMenuW(menu, MF_STRING, kCmdQuit,  L"退出");

    // 必须先把 owner 提到前台，否则点菜单外面菜单不消失
    SetForegroundWindow(owner);
    POINT pt{};
    GetCursorPos(&pt);
    UINT cmd = (UINT)TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                                    pt.x, pt.y, 0, owner, nullptr);
    // 处理完补一个 WM_NULL，否则菜单残留
    PostMessageW(owner, WM_NULL, 0, 0);
    DestroyMenu(menu);

    if (cmd == 0) { logf("[tray] menu dismissed"); return; }

    logf("[tray] menu cmd=%u", cmd);
    switch (cmd) {
    case kCmdShow:  PostMessageW(owner, kTrayMsg, kCmdShow, 0);  break;
    case kCmdAbout: PostMessageW(owner, kTrayMsg, kCmdAbout, 0); break;
    case kCmdQuit:  PostMessageW(owner, kTrayMsg, kCmdQuit, 0);  break;
    default: break;
    }
}

void Tray::handleNotify(HWND owner, LPARAM lp) {
    if (!installed_) return;
    HWND target = owner ? owner : owner_;

    switch ((UINT)LOWORD(lp)) {
    case WM_RBUTTONUP:
    case WM_CONTEXTMENU:
        logf("[tray] right click");
        popupMenu(target);
        break;
    case WM_LBUTTONDBLCLK:
        logf("[tray] left double click -> show");
        PostMessageW(target, kTrayMsg, kCmdShow, 0);
        break;
    case WM_LBUTTONUP:
        logf("[tray] left click");
        break;
    default:
        break;
    }
}

} // namespace bd
