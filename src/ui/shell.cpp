#include "ui/shell.h"
#include "core/version.h"
#include "core/log.h"
#include "core/str.h"
#include "core/qr.h"
#include "core/http.h"
#include "bili/api.h"
#include "core/update.h"
#include "dl/ffmpeg.h"
#include "dl/downloader.h"
#include "dl/extras.h"
#include "dl/tasks_store.h"
#include "ui/tray.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>
#include <shlobj.h>
#include <objbase.h>
#include <wincodec.h>
#include <cstdio>

#pragma comment(lib, "dwmapi.lib")

namespace bd {

Shell& Shell::get() { static Shell s; return s; }

// ============================================================
// 布局常量（对齐原版 CSS）
// ============================================================
static constexpr float kMenuW     = 50.0f;   // --left-menu-width
static constexpr float kBarH      = 28.0f;   // --app-bar-height
static constexpr float kMenuBtn   = 34.0f;   // --app-left-menu-active-width/height
static constexpr float kMenuRadius= 6.5f;

// 从 "SESSDATA=xxx; DedeUserID=123; ..." 里取某个键的值。
// 按 "key=" 逐段精确匹配：直接 find("DedeUserID=") 会先命中 DedeUserID__ckMd5，
// 取到的就是校验值而不是 uid。
static std::string cookieValueOf(const std::string& cookie, const char* key) {
    const std::string want(key);
    size_t pos = 0;
    while (pos < cookie.size()) {
        size_t end = cookie.find(';', pos);
        if (end == std::string::npos) end = cookie.size();
        std::string seg = cookie.substr(pos, end - pos);
        // 去掉段首空白（"; " 拼接时第二段起带一个空格）
        size_t s = 0;
        while (s < seg.size() && (seg[s] == ' ' || seg[s] == '\t')) ++s;
        if (seg.compare(s, want.size() + 1, want + "=") == 0) return seg.substr(s + want.size() + 1);
        pos = end + 1;
    }
    return {};
}

RectF Shell::titleBarRect() const { return R(kMenuW, 0, (float)gfx_.width() - kMenuW, kBarH); }
RectF Shell::menuRect()     const { return R(0, 0, kMenuW, (float)gfx_.height()); }
RectF Shell::bodyRect()     const {
    return R(kMenuW, kBarH, (float)gfx_.width() - kMenuW, (float)gfx_.height() - kBarH);
}

// ============================================================
// 创建窗口
// ============================================================
bool Shell::create(HINSTANCE hinst, int nCmdShow) {
    hinst_ = hinst;
    auto& cfg = Settings::get();

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = &Shell::wndProc;
    wc.hInstance     = hinst;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = BD_WNDCLASS;
    wc.hIcon         = LoadIconW(hinst, L"IDI_APP");
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm       = wc.hIcon;
    if (!RegisterClassExW(&wc)) {
        DWORD e = GetLastError();
        if (e != ERROR_CLASS_ALREADY_EXISTS) { logf("RegisterClassEx failed: %lu", e); return false; }
    }

    int w = cfg.windowW > 480 ? cfg.windowW : 1180;
    int h = cfg.windowH > 360 ? cfg.windowH : 760;
    // 夹到当前显示器工作区内，避免历史配置把窗口开到屏幕外/超出屏幕
    {
        HMONITOR mon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            const int aw = mi.rcWork.right - mi.rcWork.left;
            const int ah = mi.rcWork.bottom - mi.rcWork.top;
            if (w > aw) w = aw;
            if (h > ah) h = ah;
            if (w < 720) w = 720;
            if (h < 480) h = 480;
            if (w > aw) w = aw;
            if (h > ah) h = ah;
        }
    }
    int x = cfg.windowX, y = cfg.windowY;
    if (x < -10000 || y < -10000) { x = CW_USEDEFAULT; y = CW_USEDEFAULT; }

    hwnd_ = CreateWindowExW(
        0, BD_WNDCLASS, L"bilidown-ce",
        WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_CLIPCHILDREN,
        x, y, w, h, nullptr, nullptr, hinst, this);

    if (!hwnd_) { logf("CreateWindowEx failed: %lu", GetLastError()); return false; }

    // Win11 圆角 + 深色标题（自绘窗口其实用不上，但保留阴影）
    BOOL dark = cfg.darkTheme ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd_, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    MARGINS m{1,1,1,1};
    DwmExtendFrameIntoClientArea(hwnd_, &m);

    if (!gfx_.init(hwnd_)) { logf("Graphics::init failed"); return false; }
    // dpi_ 必须与渲染层同源：布局坐标是「逻辑像素」，鼠标/布局都除以它。
    // 之前 dpi_ 只在 WM_DPICHANGED 里赋值，冷启动永远是 1.0，
    // 而实际缩放 125% → 绘制用逻辑宽、命中用物理坐标，整体偏移一倍多。
    dpi_ = gfx_.dpiScale();
    if (!(dpi_ > 0.1f)) dpi_ = 1.0f;
    {   // init 之前那次 WM_SIZE 会因 rt_ 未建而静默失效，这里补一次
        RECT rc0{}; GetClientRect(hwnd_, &rc0);
        gfx_.resize((UINT)(rc0.right - rc0.left), (UINT)(rc0.bottom - rc0.top));
    }
    logf("init dpi=%.2f client=%ux%u logical=%ux%u",
         dpi_, (unsigned)(gfx_.width() * dpi_), (unsigned)(gfx_.height() * dpi_),
         gfx_.width(), gfx_.height());

    st_.dark = cfg.darkTheme;
    theme::setDark(st_.dark);

    // 恢复登录态
    if (!cfg.cookie.empty()) {
        httpGlobalCookie(ws2u8(cfg.cookie));
        if (!cfg.buid.empty()) { /* 由 refreshUser 拉取 */ }
    }

    // 首屏许可协议：只在「没同意过」或「条款版本变了」时拦一次
    st_.eulaOpen = !(cfg.eulaAccepted && cfg.eulaVersion >= kEulaVersion);
    logf("[eula] accepted=%d storedVer=%d required=%d -> open=%d",
         cfg.eulaAccepted ? 1 : 0, cfg.eulaVersion, kEulaVersion, st_.eulaOpen ? 1 : 0);

    // 下载器
    Downloader::get().setMaxConcurrent(cfg.maxDownCount);
    Downloader::get().start();
    Downloader::get().onProgressChanged = [this](int id) {
        postUi([this, id] { (void)id; dirty_ = true; });
    };
    Downloader::get().onStateChanged = [this](int id) {
        postUi([this, id] { (void)id; st_.taskIds = {}; dirty_ = true; });
    };

    // 从 tasks.json 恢复历史记录（终态任务，不入队、不下载）
    for (auto& t : tasksLoad()) Downloader::get().seedHistory(t);

    ShowWindow(hwnd_, nCmdShow);
    UpdateWindow(hwnd_);
    refreshUser();

    // 托盘图标：窗口可见之后再装，避免隐藏状态下 NIM_ADD 失败
    Tray::get().install(hwnd_, hinst_);

    // 拖放：把 .txt（或链接文件）拖进窗口直接解析
    DragAcceptFiles(hwnd_, TRUE);
    return true;
}

void Shell::shutdown() {
    Tray::get().remove();

    {
        std::lock_guard<std::mutex> lk(poolMutex_);
        poolStop_ = true;
    }
    poolCv_.notify_all();
    for (auto& t : pool_) if (t.joinable()) t.join();
    pool_.clear();

    Downloader::get().stop();
    gfx_.shutdown();
    if (hwnd_) { DestroyWindow(hwnd_); hwnd_ = nullptr; }
}

void Shell::runAsync(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lk(poolMutex_);
        if (poolStop_) return;
        if (pool_.empty()) {
            const int n = 3;                     // 解析 / 登录 / 取流互不阻塞
            for (int i = 0; i < n; ++i) {
                pool_.emplace_back([this] {
                    for (;;) {
                        std::function<void()> job;
                        {
                            std::unique_lock<std::mutex> lk(poolMutex_);
                            poolCv_.wait(lk, [this] { return poolStop_ || !poolQueue_.empty(); });
                            if (poolStop_ && poolQueue_.empty()) return;
                            job = std::move(poolQueue_.front());
                            poolQueue_.pop_front();
                        }
                        job();
                    }
                });
            }
        }
        poolQueue_.push_back(std::move(fn));
    }
    poolCv_.notify_one();
}

// 60ms 心跳：动画相位 + 状态机推进（不做任何阻塞 IO）
void Shell::tick() {
    lastTick_ = UI::nowSeconds();

    // toast 到期
    if (st_.showToast && lastTick_ > st_.toastUntil) {
        st_.showToast = false;
        st_.toastText.clear();
    }

    // 扫码轮询：每 1.8s 一次，只在等待中
    if ((st_.loginState == 1 || st_.loginState == 2)
        && lastTick_ - lastPollLogin_ > 1.8) {
        lastPollLogin_ = lastTick_;
        pollLogin();
    }

    // 下载列表跟随下载器（新任务进入时补齐）
    auto snap = Downloader::get().snapshot();
    if (snap.size() != st_.taskIds.size()) {
        st_.taskIds.clear();
        for (const auto& t : snap) st_.taskIds.push_back(t.id);
    }

    // 任务列表落盘（节流 3s + 变化签名）
    {
        uint64_t sig = (uint64_t)snap.size() * 1000003ull;
        int doneCount = 0;
        uint64_t stateSum = 0;
        for (const auto& t : snap) {
            if (t.state == TaskState::Done) ++doneCount;
            stateSum += (uint64_t)(int)t.state + (uint64_t)t.id * 7u;
        }
        sig += (uint64_t)doneCount * 1009ull + stateSum;

        const int64_t tNow = nowMs();
        if (sig != saveSig_ && (double)(tNow - lastSaveMs_) >= 3000.0) {
            saveSig_ = sig;
            lastSaveMs_ = (double)tNow;
            tasksSave(snap);
        }
    }
}

// 真正退出：保存窗口尺寸 + 落盘，然后允许 WM_CLOSE 走销毁流程
void Shell::quitApp() {
    if (allowClose_) return;
    logf("[tray] quit");

    auto& c = Settings::get();
    // 最大化/最小化时保存的是「还原后」的窗口矩形，否则下次启动会开成超出屏幕的大小
    WINDOWPLACEMENT wp2{};
    wp2.length = sizeof(wp2);
    if (hwnd_ && GetWindowPlacement(hwnd_, &wp2) && wp2.showCmd != SW_SHOWMINIMIZED) {
        RECT r = wp2.rcNormalPosition;
        c.windowX = r.left; c.windowY = r.top;
        c.windowW = r.right - r.left; c.windowH = r.bottom - r.top;
    } else if (hwnd_) {
        RECT rc; GetWindowRect(hwnd_, &rc);
        c.windowX = rc.left; c.windowY = rc.top;
        c.windowW = rc.right - rc.left; c.windowH = rc.bottom - rc.top;
    }
    c.save();

    tasksSave(Downloader::get().snapshot());     // 退出前强制落盘一次

    allowClose_ = true;
    if (hwnd_) PostMessageW(hwnd_, WM_CLOSE, 0, 0);
    else running_ = false;
}

// ============================================================
// 消息循环
// ============================================================
int Shell::run() {
    MSG msg;
    // 60ms 定时器驱动动画（spinner / 光标闪烁 / 二维码轮询 / 下载进度）
    SetTimer(hwnd_, kTickTimer, 60, nullptr);
    while (running_ && GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    KillTimer(hwnd_, kTickTimer);
    return 0;
}

void Shell::postUi(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lk(qMutex_);
        uiQueue_.push_back(std::move(fn));
    }
    if (hwnd_) PostMessageW(hwnd_, WM_APP + 1, 0, 0);
}

void Shell::pumpUiQueue() {
    std::vector<std::function<void()>> local;
    {
        std::lock_guard<std::mutex> lk(qMutex_);
        local.swap(uiQueue_);
    }
    for (auto& f : local) f();
    if (!local.empty()) dirty_ = true;
}

LRESULT CALLBACK Shell::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Shell* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<Shell*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
    } else {
        self = reinterpret_cast<Shell*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        LRESULT r = self->handleMessage(hwnd, msg, wp, lp);
        // 立即模式：任何输入把 dirty_ 置位后，必须主动请求重绘，否则界面永不刷新
        if (self->dirty_ && msg != WM_PAINT && msg != WM_NCPAINT) {
            self->dirty_ = false;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return r;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT Shell::handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_APP + 1:
        pumpUiQueue();
        return 0;

    // 托盘：lp != 0 是鼠标事件，lp == 0 是菜单命令（wp 是命令 id）
    case kTrayMsg:
        if (lp != 0) {
            Tray::get().handleNotify(hwnd, lp);
            return 0;
        }
        switch (wp) {
        case 1:                                  // 显示主界面
            logf("[tray] show window");
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
            dirty_ = true;
            return 0;
        case 2:                                  // 关于
            logf("[tray] open about");
            // 窗口可能已经最小化到托盘：不先拉起来，「关于」只会画在一个看不见的窗口上
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
            st_.aboutOpen = true;
            dirty_ = true;
            return 0;
        case 3:                                  // 退出
            quitApp();
            return 0;
        default:
            return 0;
        }

    case WM_TIMER:
        if (wp == kTickTimer) {
            tick();                      // 动画/轮询推进
            dirty_ = true;
            return 0;
        }
        break;

    case WM_ERASEBKGND:
        return 1;                        // D2D 自己画

    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        render();
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) {
            gfx_.resize(LOWORD(lp), HIWORD(lp));
            dirty_ = true;
        }
        return 0;

    case WM_DPICHANGED: {
        auto r = reinterpret_cast<RECT*>(lp);
        // 消息参数带着新 DPI，先同步再 resize（resize 内部按新 dpi 重算逻辑尺寸）
        gfx_.SetDpi(static_cast<float>(HIWORD(wp)) / 96.0f);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        RECT rcw{}; GetClientRect(hwnd, &rcw);
        gfx_.resize((UINT)(rcw.right - rcw.left), (UINT)(rcw.bottom - rcw.top));
        dpi_ = gfx_.dpiScale();
        if (!(dpi_ > 0.1f)) dpi_ = HIWORD(wp) / 96.0f;
        dirty_ = true;
        return 0;
    }

    case WM_GETMINMAXINFO: {
        auto mmi = reinterpret_cast<MINMAXINFO*>(lp);
        // MINMAXINFO 是物理像素：按 dpi 放大，否则 125% 屏上实际可用逻辑宽远小于设计稿
        mmi->ptMinTrackSize.x = (LONG)std::lround(720.0f * (dpi_ > 0.1f ? dpi_ : 1.0f));
        mmi->ptMinTrackSize.y = (LONG)std::lround(480.0f * (dpi_ > 0.1f ? dpi_ : 1.0f));
        // 最大化目标 = 显示器工作区（让开任务栏），而不是整块屏幕
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            mmi->ptMaxPosition.x = mi.rcWork.left - mi.rcMonitor.left;
            mmi->ptMaxPosition.y = mi.rcWork.top - mi.rcMonitor.top;
            mmi->ptMaxSize.x     = mi.rcWork.right - mi.rcWork.left;
            mmi->ptMaxSize.y     = mi.rcWork.bottom - mi.rcWork.top;
        }
        return 0;
    }

    case WM_NCHITTEST: {
        // 自绘标题栏：顶 28 像素可拖；四周 6px 可缩放
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &pt);
        RECT rc; GetClientRect(hwnd, &rc);
        // 最大化时不能有缩放边框，否则边缘一圈会变成缩放热区、拖不动
        const bool zoomed = IsZoomed(hwnd) != 0;
        const int bw = zoomed ? 0 : 6;
        bool left   = bw && pt.x < bw, right = bw && pt.x >= rc.right - bw;
        bool top    = bw && pt.y < bw, bottom = bw && pt.y >= rc.bottom - bw;
        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;
        float lx = pt.x / dpi_, ly = pt.y / dpi_;
        if (ly < kBarH && lx >= kMenuW) {
            // 右侧三个按钮不拖
            float ctrlW = 39.0f * 3;
            float bodyW = (float)gfx_.width();
            if (lx > bodyW - ctrlW) return HTCLIENT;
            float r = bodyW - ctrlW;
            (void)r;
            return HTCAPTION;
        }
        return HTCLIENT;
    }

    case WM_NCCALCSIZE:
        if (wp) {
            // 去边框：客户区 = 窗口矩形。
            // 但最大化时系统会把窗口外扩一个 resize frame，必须收回到工作区，
            // 否则客户区比屏幕还大（实测 gw=1549 gh=973 > 屏幕 1536x960），
            // 会盖住任务栏、并让鼠标坐标整体溢出。
            if (IsZoomed(hwnd)) {
                auto np = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
                HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(mon, &mi)) {
                    np->rgrc[0] = mi.rcWork;
                } else {
                    np->rgrc[0].left   += 8;
                    np->rgrc[0].top    += 8;
                    np->rgrc[0].right  -= 8;
                    np->rgrc[0].bottom -= 8;
                }
            }
            return 0;
        }
        break;

    case WM_MOUSEMOVE: {
        in_.mx = GET_X_LPARAM(lp) / dpi_;
        in_.my = GET_Y_LPARAM(lp) / dpi_;
        // 追踪离开事件
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        dirty_ = true;
        return 0;
    }

    case WM_MOUSELEAVE:
        in_.mx = in_.my = -1;
        dirty_ = true;
        return 0;

    case WM_LBUTTONDOWN: {
        SetCapture(hwnd);
        in_.mx = GET_X_LPARAM(lp) / dpi_;
        in_.my = GET_Y_LPARAM(lp) / dpi_;
        in_.pressMx = in_.mx;
        in_.pressMy = in_.my;
        in_.mouseDown = true;
        in_.mousePressed = true;
        dirty_ = true;
        return 0;
    }

    case WM_LBUTTONUP: {
        ReleaseCapture();
        in_.mx = GET_X_LPARAM(lp) / dpi_;
        in_.my = GET_Y_LPARAM(lp) / dpi_;
        in_.relMx = in_.mx;
        in_.relMy = in_.my;
        in_.mouseDown = false;
        in_.mouseReleased = true;
        in_.relMx = in_.mx;
        in_.relMy = in_.my;
        // 不要在这里清 pressMx：checkbox/radio 是在 UP 这一帧用 mouseReleased +
        // pressMx 判定命中的，提前清零会让它们全部点不动。统一在 clearFrameInput 收尾。
        dirty_ = true;
        return 0;
    }

    case WM_RBUTTONUP:
        in_.rightClicked = true;
        dirty_ = true;
        return 0;

    case WM_MOUSEWHEEL: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &pt);
        in_.mx = pt.x / dpi_;
        in_.my = pt.y / dpi_;
        in_.wheel += GET_WHEEL_DELTA_WPARAM(wp) / (float)WHEEL_DELTA;
        dirty_ = true;
        return 0;
    }

    case WM_CHAR:
        if (wp >= 0x20 || wp == '\t') {
            if (wp != '\b' && wp != 0x7F) in_.chars.push_back((wchar_t)wp);
        }
        dirty_ = true;
        return 0;

    case WM_KEYDOWN: {
        bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        in_.ctrl  = ctrl;
        in_.shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        switch (wp) {
        case VK_BACK:   in_.keyBackspace = true; break;
        case VK_DELETE: in_.keyDelete = true; break;
        case VK_RETURN: in_.keyEnter = true; break;
        case VK_ESCAPE: in_.keyEsc = true; break;
        case VK_LEFT:   in_.keyLeft = true; break;
        case VK_RIGHT:  in_.keyRight = true; break;
        case VK_HOME:   in_.keyHome = true; break;
        case VK_END:    in_.keyEnd = true; break;
        case VK_UP:     in_.keyUp = true; break;
        case VK_DOWN:   in_.keyDown = true; break;
        case VK_TAB:    in_.keyTab = true; break;
        case 'A': if (ctrl) in_.keyCtrlA = true; break;
        case 'C': if (ctrl) in_.keyCtrlC = true; break;
        case 'V': if (ctrl) in_.keyCtrlV = true; break;
        case 'X': if (ctrl) in_.keyCtrlX = true; break;
        default: break;
        }
        dirty_ = true;
        return 0;
    }

    case WM_CLOSE: {
        // 不退出，收进托盘（对齐原版行为）。真正退出走 Tray「退出」→ quitApp()。
        if (!allowClose_) {
            logf("[tray] WM_CLOSE -> hide to tray");
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        }
        // allowClose_：尺寸/配置/任务列表已在 quitApp() 里存过，这里只收尾
        running_ = false;
        PostQuitMessage(0);
        return 0;
    }

    case WM_KILLFOCUS:
        // 窗口丢掉键盘焦点：焦点框、按住态、半截输入全部作废
        UI::clearFocus();
        in_.mouseDown = false;
        in_.mousePressed = in_.mouseReleased = false;
        in_.chars.clear();
        in_.ctrl = in_.shift = false;
        in_.pressMx = in_.pressMy = -1.0f;
        dirty_ = true;
        return 0;

    case WM_CAPTURECHANGED:
        // capture 被系统收走（Alt+Tab / UAC / 模态框）：别再以为鼠标还按着
        in_.mouseDown = false;
        in_.pressMx = in_.pressMy = -1.0f;
        dirty_ = true;
        return 0;

    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE) {
            in_.ctrl = in_.shift = false;
            in_.mouseDown = false;
            dirty_ = true;
        } else if (LOWORD(wp) == WA_ACTIVE || LOWORD(wp) == WA_CLICKACTIVE) {
            // 回到前台时看一眼剪贴板：原版开头那句「已拿到焦点，可直接粘贴链接🫡」
            // 就是为这个场景做的。只在搜索框空着的时候自动填，不打断用户输入。
            if (st_.searchInput.empty() && !st_.parsing) {
                std::wstring clip;
                if (clipGet(clip) && !clip.empty()) onClipboardText(clip);
            }
        }
        return 0;

    case WM_DROPFILES: {
        // 拖进来的文件：.txt 读内容（里面有 B 站链接就解析），其它文件忽略
        HDROP hDrop = (HDROP)wp;
        UINT n = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
        if (n > 0) {
            wchar_t path[MAX_PATH]{};
            if (DragQueryFileW(hDrop, 0, path, MAX_PATH) > 0) {
                std::wstring ws(path);
                std::string u8 = ws2u8(ws);
                size_t dot = u8.rfind('.');
                if (dot != std::string::npos && (u8.compare(dot, 5, ".txt") == 0)) {
                    std::string body;
                    FILE* f = nullptr;
                    if (_wfopen_s(&f, path, L"rb") == 0 && f) {
                        std::fseek(f, 0, SEEK_END);
                        long sz = std::ftell(f);
                        std::fseek(f, 0, SEEK_SET);
                        if (sz > 0 && sz < 1024 * 1024) {   // 最多读 1MB，防误拖大文件
                            body.resize((size_t)sz);
                            if (std::fread(&body[0], 1, (size_t)sz, f) != (size_t)sz) body.clear();
                        }
                        std::fclose(f);
                    }
                    if (!body.empty() &&
                        (body.find("bilibili.com") != std::string::npos ||
                         body.find("b23.tv") != std::string::npos))
                        startParse(u82ws(body));
                }
            }
        }
        DragFinish(hDrop);
        return 0;
    }

    case WM_DESTROY:
        running_ = false;
        PostQuitMessage(0);
        return 0;

    default: break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ============================================================
// 渲染
// ============================================================
void Shell::clearFrameInput() {
    in_.mousePressed = false;
    in_.mouseReleased = false;
    in_.rightClicked = false;
    in_.wheel = 0;
    in_.chars.clear();
    in_.keyBackspace = in_.keyDelete = in_.keyEnter = in_.keyEsc = false;
    in_.keyLeft = in_.keyRight = in_.keyHome = in_.keyEnd = false;
    in_.keyUp = in_.keyDown = in_.keyTab = false;
    in_.keyCtrlA = in_.keyCtrlC = in_.keyCtrlV = in_.keyCtrlX = false;
    // 按下点只在按键松开后的这一帧末失效：本帧内 mouseReleased 判定仍要读它
    if (!in_.mouseDown) { in_.pressMx = in_.pressMy = -1.0f; }
    in_.relMx = in_.relMy = -1.0f;
}

void Shell::render() {
    // 重入保护：ShellExecuteW / MessageBoxW 会同步泵消息，在按钮回调里嵌套进
    // WM_PAINT → render()。此时本帧的 mouseReleased 尚未被 clearFrameInput 清掉，
    // 同一个点击会被重复命中（一次点击弹出 2~3 个网页）。嵌套帧直接丢弃。
    if (inRender_) {
        logf("[render] re-entered, dropped");
        return;
    }
    struct RenderGuard {
        bool& flag;
        explicit RenderGuard(bool& f) : flag(f) { flag = true; }
        ~RenderGuard() { flag = false; }
    } guard(inRender_);

    if (!gfx_.valid()) {
        gfx_.init(hwnd_);
        // 早退也必须清一次性输入：否则按下/字符会滞留，恢复渲染时被误当成"刚发生"
        if (!gfx_.valid()) { clearFrameInput(); return; }
    }

    const auto& pal = theme::get(st_.dark);
    dpi_ = gfx_.dpiScale();       // 每帧与渲染层对齐，避免缓存过期导致命中偏移
    if (!(dpi_ > 0.1f)) dpi_ = 1.0f;

    gfx_.begin();

    // 背景
    gfx_.fillRect(R(0, 0, (float)gfx_.width(), (float)gfx_.height()), theme::c(pal.bg));

    // ---- 首屏许可协议：阻断式，画完直接返回，主界面一点都不画
    //
    // 为什么不「画完主界面再盖一层遮罩」：UI::button 在 mouseReleased 落在矩形内时
    // 就触发，遮罩挡得住视觉挡不住命中 —— 点在「同意并继续」上的同一坐标会同时
    // 命中底下的页面按钮。直接把主界面整块跳过最省事，也最不容易出错。
    if (st_.eulaOpen) {
        UI ui(gfx_, in_);
        PageContext ctx{ *this, gfx_, ui, st_, bodyRect() };
        if (drawEulaDialog(ctx)) {
            Settings& s = cfg();
            s.eulaAccepted = true;
            s.eulaVersion  = kEulaVersion;
            if (!s.save()) logf("[eula] save settings failed");
            st_.eulaOpen = false;
            // 这一帧画的是许可页，下一帧得重画主界面
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        gfx_.end();
        clearFrameInput();
        dirty_ = false;
        return;
    }

    drawLeftMenu();
    drawTitleBar();

    // 内容区
    {
        UI ui(gfx_, in_);
        PageContext ctx{ *this, gfx_, ui, st_, bodyRect() };
        switch (st_.page) {
        case PageId::Search:   drawSearchPage(ctx);   break;
        case PageId::Download: drawDownloadPage(ctx); break;
        case PageId::Account:  drawAccountPage(ctx);  break;
        case PageId::Setting:  drawSettingPage(ctx);  break;
        }

        // 关于弹窗画在所有页面之上（仍在同一 UI 上下文内，按钮命中正常）
        if (st_.aboutOpen) drawAboutDialog(ctx);
        // 批量面板在这之上（同样是模态浮层）
        if (st_.batchOpen) drawBatchDialog(ctx);
    }

    drawToast();

    gfx_.end();

    clearFrameInput();

    if (st_.showToast && UI::nowSeconds() > st_.toastUntil) {
        st_.showToast = false;
        dirty_ = true;
    }
    if (st_.showToast) {
        SetTimer(hwnd_, 1, 60, nullptr);
    }
    dirty_ = false;
}

void Shell::drawTitleBar() {
    const auto& pal = theme::get(st_.dark);
    RectF bar = titleBarRect();
    gfx_.fillRect(bar, theme::c(pal.barBg));
    gfx_.drawLine(bar.x, bar.b() - 0.5f, bar.r(), bar.b() - 0.5f, theme::c(pal.border), 1.0f);

    // 左上角：图标 + 名字。图标直接取 exe 里的 IDI_APP，和窗口/托盘是同一张，
    // 换了 assets/app.ico 重编一次三处一起变。取不到就只画文字。
    float nameX = bar.x + 10.0f;
    const float iconSz = 16.0f;
    if (ID2D1Bitmap* ico = gfx_.loadImageFromResource(L"IDI_APP")) {
        RectF ir = R(nameX, bar.y + (bar.h - iconSz) * 0.5f, iconSz, iconSz);
        gfx_.drawImage(ico, ir, 3.0f);
        nameX = ir.r() + 7.0f;
    }
    auto* f = gfx_.fmt(L"Microsoft YaHei UI", 12.0f, 400, 0, 1);
    gfx_.text(L"bilidown-ce", R(nameX, bar.y, std::max(40.0f, bar.r() - 130.0f - nameX), bar.h),
              f, theme::c(pal.textSub, 0.85f));

    // 右侧控制按钮：min / max / close
    float bw = 39.0f, bh = bar.h;
    float x0 = bar.r() - bw * 3;
    const wchar_t* glyphs[3] = { L"\uE921", L"\uE922", L"\uE8BB" };  // MDL2: ChromeMinimize/ChromeMaximize/ChromeClose
    for (int i = 0; i < 3; ++i) {
        RectF r = R(x0 + bw * i, bar.y, bw, bh);
        bool hov = r.has(in_.mx, in_.my);
        if (hov) {
            Color hb = (i == 2) ? theme::c(0xe81123, 0.95f) : theme::c(0x000000, st_.dark ? 0.12f : 0.06f);
            gfx_.fillRect(r, hb);
        }
        auto* gf = gfx_.fmt(L"Segoe MDL2 Assets", 10.0f, 600, 1, 1);
        Color gc = (hov && i == 2) ? theme::c(0xffffff) : theme::c(pal.barIcon);
        gfx_.text(glyphs[i], r, gf, gc);

        if (hov && in_.mouseReleased && r.has(in_.relMx, in_.relMy)) {
            if (i == 0) ShowWindow(hwnd_, SW_MINIMIZE);
            else if (i == 1) ShowWindow(hwnd_, IsZoomed(hwnd_) ? SW_RESTORE : SW_MAXIMIZE);
            else PostMessageW(hwnd_, WM_CLOSE, 0, 0);
        }
    }
}

void Shell::drawLeftMenu() {
    const auto& pal = theme::get(st_.dark);
    RectF menu = menuRect();
    gfx_.fillRect(menu, theme::c(pal.menuBg));

    struct Item { PageId page; const wchar_t* glyph; };
    static const Item items[] = {
        { PageId::Search,   L"\uE721" },   // Search
        { PageId::Download, L"\uE896" },   // Download
        { PageId::Account,  L"\uE77B" },   // Contact
    };

    float top = 14.0f + kBarH;
    for (int i = 0; i < 3; ++i) {
        RectF r = R((kMenuW - kMenuBtn) * 0.5f, top + i * (kMenuBtn + 8.0f), kMenuBtn, kMenuBtn);
        bool active = (st_.page == items[i].page);
        bool hov = r.has(in_.mx, in_.my);
        if (active)      gfx_.fillRound(r, theme::c(pal.menuActiveBg), kMenuRadius);
        else if (hov)    gfx_.fillRound(r, theme::c(pal.menuHoverBg), kMenuRadius);

        auto* gf = gfx_.fmt(L"Segoe MDL2 Assets", 18.0f, 400, 1, 1);
        Color gc = active ? theme::c(pal.menuActive) : theme::c(pal.menuSvg);
        gfx_.text(items[i].glyph, r, gf, gc);

        if (hov && in_.mouseReleased && r.has(in_.relMx, in_.relMy)) setPage(items[i].page);
    }

    // 底部：设置 + 主题切换
    float by = (float)gfx_.height() - 13.0f - 42.0f - (kMenuBtn + 10.0f);
    {
        RectF r = R((kMenuW - kMenuBtn) * 0.5f, by, kMenuBtn, kMenuBtn);
        bool active = (st_.page == PageId::Setting);
        bool hov = r.has(in_.mx, in_.my);
        if (active)   gfx_.fillRound(r, theme::c(pal.menuActiveBg), kMenuRadius);
        else if (hov) gfx_.fillRound(r, theme::c(pal.menuHoverBg), kMenuRadius);
        auto* gf = gfx_.fmt(L"Segoe MDL2 Assets", 18.0f, 400, 1, 1);
        gfx_.text(L"\uE713", r, gf, active ? theme::c(pal.menuActive) : theme::c(pal.menuSvg));
        if (hov && in_.mouseReleased && r.has(in_.relMx, in_.relMy)) setPage(PageId::Setting);
    }
    {
        RectF r = R((kMenuW - kMenuBtn) * 0.5f, by + kMenuBtn + 10.0f, kMenuBtn, kMenuBtn);
        bool hov = r.has(in_.mx, in_.my);
        if (hov) gfx_.fillRound(r, theme::c(pal.menuHoverBg), kMenuRadius);
        auto* gf = gfx_.fmt(L"Segoe MDL2 Assets", 18.0f, 400, 1, 1);
        gfx_.text(st_.dark ? L"\uE706" : L"\uE708", r, gf, theme::c(0x969696));
        if (hov && in_.mouseReleased && r.has(in_.relMx, in_.relMy)) {
            st_.dark = !st_.dark;
            theme::setDark(st_.dark);
            Settings::get().darkTheme = st_.dark;
            Settings::get().save();
            dirty_ = true;
        }
    }
}

void Shell::drawToast() {
    if (!st_.showToast) return;
    const auto& pal = theme::get(st_.dark);
    // 居中：水平 + 垂直都对齐到气泡中心（原先 align=0 是左对齐，所以文字贴左边）
    auto* f = gfx_.fmt(L"Microsoft YaHei UI", 14.0f, 400, 1, 1);
    float tw = gfx_.textWidth(st_.toastText, f);
    float maxW = (float)gfx_.width() - 120.0f;
    if (tw > maxW) tw = maxW;
    float w = tw + 44.0f, h = 42.0f;
    RectF r = R(((float)gfx_.width() - w) * 0.5f, 47.0f, w, h);
    gfx_.fillRound(r, theme::c(pal.toastBg, 0.96f), 8.0f);
    gfx_.text(st_.toastText, r, f, theme::c(pal.toastText));
}

// ============================================================
// 副作用
// ============================================================
void Shell::setPage(PageId p) {
    if (st_.page == p) return;
    st_.page = p;
    UI::clearFocus();                 // 焦点属于页面，切页即失效
    in_.pressMx = in_.pressMy = -1.0f;
    dirty_ = true;
}

void Shell::onClipboardText(const std::wstring& text) {
    if (text == lastClip_) return;                 // 剪贴板没变过，不重复处理
    lastClip_ = text;
    std::string u8 = ws2u8(text);
    if (u8.find("bilibili.com") == std::string::npos && u8.find("b23.tv") == std::string::npos)
        return;                                    // 无关文本不触发
    st_.searchInput = text;                        // 填进搜索框
    dirty_ = true;
    startParse(text);                              // 直接走解析（自动识别窗口激活那次）
}

void Shell::startParse(const std::wstring& input) {
    std::string u8 = ws2u8(input);
    u8 = trim(u8);
    if (u8.empty()) return;

    st_.parsing = true;
    st_.parseError.clear();
    st_.video.reset();
    st_.playCache.clear();
    st_.selectedPage = 0;
    st_.pickReset();
    st_.parseStartedAt = UI::nowSeconds();
    st_.searchTip = L"正在解析…";
    dirty_ = true;

    // 网络解析放在后台线程，完成后 postUi 回主线程改状态
    runAsync([this, u8] {
        std::string err;
        ParsedLink link = parseBiliLink(u8);
        if (!link.ok) {
            std::string e = link.error.empty() ? "无法识别的链接" : link.error;
            postUi([this, e] {
                st_.parsing = false;
                st_.parseError = e;
                st_.searchTip = L"解析失败，请检查链接";
                dirty_ = true;
            });
            return;
        }
        VideoInfo vi = link.bvid.empty() ? getVideoInfoByAid(link.aid) : getVideoInfo(link.bvid);
        int linkPage = link.page;
        std::string linkBvid = link.bvid;
        if (vi.bvid.empty() || vi.title.empty()) {
            postUi([this] {
                st_.parsing = false;
                st_.parseError = "解析视频信息失败";
                st_.searchTip = L"解析失败";
                dirty_ = true;
            });
            return;
        }
        postUi([this, vi, linkPage, linkBvid] {
            st_.video = std::make_shared<VideoInfo>(vi);
            st_.parsing = false;
            if (linkPage > 0 && linkPage <= (int)vi.pages.size()) st_.selectedPage = linkPage - 1;
            st_.searchTip = L"解析成功";
            fillPickItems(vi, linkPage, linkBvid);
            dirty_ = true;
        });
    });
}

// 解析成功后决定要不要进多选列表：合集 / 多分P 都算
void Shell::fillPickItems(const VideoInfo& vi, int focusPage, const std::string& focusBvid) {
    st_.pickReset();

    std::vector<PickItem> items;
    if (vi.isSeason && vi.sections.size() > 1) {
        for (size_t i = 0; i < vi.sections.size(); ++i) {
            const VideoInfo& e = vi.sections[i];
            PickItem p;
            p.bvid     = e.bvid;
            p.cid      = e.cid > 0 ? e.cid : (e.pages.empty() ? 0 : e.pages.front().cid);
            p.page     = static_cast<int>(i) + 1;
            p.title    = e.title;
            p.duration = e.duration;
            p.cover    = e.cover.empty() ? vi.cover : e.cover;
            p.pubdate  = e.pubdate > 0 ? e.pubdate : vi.pubdate;
            p.desc     = e.desc.empty() ? vi.desc : e.desc;
            items.push_back(std::move(p));
        }
    } else if (vi.pages.size() > 1) {
        for (size_t i = 0; i < vi.pages.size(); ++i) {
            const VideoPage& vp = vi.pages[i];
            PickItem p;
            p.bvid     = vi.bvid;
            p.cid      = vp.cid;
            p.page     = vp.page > 0 ? vp.page : static_cast<int>(i) + 1;
            p.title    = vp.title;
            p.duration = vp.duration;
            p.cover    = vi.cover;   // 分P 共用主封面
            p.pubdate  = vi.pubdate;
            p.desc     = vi.desc;
            items.push_back(std::move(p));
        }
    }

    if (items.empty() && vi.cid > 0) {
        // 单视频：也走确认卡，只是列表里只有一条、不显示列表页
        PickItem p;
        p.bvid     = vi.bvid;
        p.cid      = vi.cid;
        p.page     = 1;
        p.title    = vi.title;
        p.duration = vi.duration;
        p.cover    = vi.cover;
        p.pubdate  = vi.pubdate;
        p.desc     = vi.desc;
        items.push_back(std::move(p));
    }

    if (items.empty()) return;   // 连 cid 都没有，没得下

    st_.pickItems   = std::move(items);
    st_.pickSel.assign(st_.pickItems.size(), 0);

    // 默认只选中链接对应的那一集：合集按链接的 BV 号定位，分 P 按链接的 p= 定位；
    // 都没写就是第一集。想下整个合集/全部多 P 时再自己点全选。
    size_t focusIdx = 0;
    if (vi.isSeason && vi.sections.size() > 1) {
        if (!focusBvid.empty()) {
            for (size_t i = 0; i < st_.pickItems.size(); ++i) {
                if (st_.pickItems[i].bvid == focusBvid) { focusIdx = i; break; }
            }
        }
    } else if (focusPage > 0) {
        for (size_t i = 0; i < st_.pickItems.size(); ++i) {
            if (st_.pickItems[i].page == focusPage) { focusIdx = i; break; }
        }
    }
    st_.pickSel[focusIdx] = 1;

    // 与该行对齐滚动，保持一致的行高常量：rowH=40 gap=6（pages.cpp drawPickList）
    const float rowH = 40.0f, gap = 6.0f, listH = 300.0f;
    const float rowY = static_cast<float>(focusIdx) * (rowH + gap);
    const float maxScroll = st_.pickItems.size() * (rowH + gap) - gap - listH;
    float target = rowY - listH * 0.35f;
    if (target < 0.0f) target = 0.0f;
    if (maxScroll > 0.0f && target > maxScroll) target = maxScroll;
    st_.pickScroll = target;

    st_.pickMode    = true;
}

void Shell::startDownload(int pageIndex, int qn, int audioQn, bool audioOnly) {
    if (!st_.video) return;
    VideoInfo vi = *st_.video;
    auto& cfg = Settings::get();
    std::wstring root = cfg.downDirectory.empty() ? Settings::defaultDownDirectory() : cfg.downDirectory;

    int64_t cid = vi.cid;
    std::string titlePage = vi.title;
    if (pageIndex >= 0 && pageIndex < (int)vi.pages.size()) {
        cid = vi.pages[pageIndex].cid;
        titlePage = vi.pages[pageIndex].title;
    }

    // 目录：单视频_<时间>_<标题>
    // 整个目录名再过一次 sanitize：时间/标题里都可能带 Windows 非法字符（如 ':'）
    std::string folderName = sanitizeFileName(
        "单视频_" + nowStamp(true) + "_" + sanitizeFileName(titlePage, 120), 199);
    std::wstring folder = root + L"\\" + u82ws(folderName);

    // 命名沿用原版：分P 用「序号-标题」，单视频直接用标题
    const int pageNo = (pageIndex >= 0 && pageIndex < (int)vi.pages.size())
                           ? vi.pages[pageIndex].page : 1;
    std::string outName;
    {
        const std::string base = sanitizeFileName(titlePage, 150);
        if (vi.pages.size() > 1) {
            outName = sanitizeFileName(std::to_string(pageNo) + "-" + base, 190);
        } else {
            outName = sanitizeFileName(base, 190);
        }
    }

    runAsync([this, vi, cid, titlePage, folder, outName, qn, audioQn, audioOnly, pageNo] {
        PlayInfo pi = getPlayInfo(vi.bvid, cid, qn, audioQn);
        if (audioOnly ? pi.audios.empty() : pi.videos.empty()) {
            std::wstring msg = L"获取播放地址失败"
                + (pi.error.empty() ? std::wstring() : L": " + u82ws(pi.error));
            postUi([this, msg] { st_.toast(msg); dirty_ = true; });
            return;
        }
        // 选第一个（优先 H.264，兼容性最好）
        const StreamTrack* v = nullptr;
        for (auto& t : pi.videos) { if (!t.isAv1 && !t.isHevc) { v = &t; break; } }
        if (!v) for (auto& t : pi.videos) { if (!t.isAv1) { v = &t; break; } }
        if (!v && !pi.videos.empty()) v = &pi.videos.front();
        const StreamTrack* a = pi.audios.empty() ? nullptr : &pi.audios.front();

        // 优先后备 URL 之外的主地址即可；本地 cookie 由 Downloader 透传
        std::string vurl = v ? v->baseUrl : std::string();
        std::string aurl = a ? a->baseUrl : std::string();
        std::string vcodec = v ? v->codecs : std::string();
        std::string acodec = a ? a->codecs : "";
        int vq = v ? (int)v->id : 0;
        int aq = a ? (int)a->id : 0;
        std::string ck = ws2u8(Settings::get().cookie);

        CreateDirectoryW(folder.c_str(), nullptr);

        DownloadTask t;
        t.bvid       = vi.bvid;
        t.cid        = cid;
        t.page       = pageNo;
        t.pageCount  = (int)vi.pages.size();
        t.title      = titlePage;
        t.outName    = outName;
        t.folder     = folder;
        t.videoUrl   = vurl;
        t.audioUrl   = aurl;
        t.videoCodec = vcodec;
        t.audioCodec = acodec;
        t.cookie     = ck;
        t.qn         = vq;
        t.audioQn    = aq;
        t.audioOnly  = audioOnly;
        t.deleteParts = true;

        // 卡片展示用元数据（下载页不回头查视频，全部入队时抄一份）
        t.cover      = vi.cover;
        t.desc       = vi.desc;
        t.pubdate    = vi.pubdate;
        t.duration   = (vi.pages.size() > 1 && pageNo >= 0 && pageNo < (int)vi.pages.size())
                           ? vi.pages[pageNo].duration : vi.duration;
        t.videoBytes = v ? v->size : 0;
        t.audioBytes = a ? a->size : 0;

        int id = Downloader::get().stage(t);
        postUi([this, id] {
            st_.toast(L"已加入待下载，可以在这里改画质");
            st_.page = PageId::Download;
            st_.dlTab = 0;                 // 停在「待下载」，让用户先看一眼再点开始
            st_.selectedTask = id;
            dirty_ = true;
        });
    });
}

// 多选批量入队：pickIdx 是 st_.pickItems 的下标
// 把当前勾选的视频按「设置里的默认画质/音质」放进待下载。
// 单条等价于原来选单视频的行为；多条走合集目录。
void Shell::enqueuePicked() {
    if (!st_.video) return;

    const auto& cfg = Settings::get();
    const int qn = cfg.videoQn;
    const int aq = cfg.audioQn;

    if (!st_.pickMode) {
        // 没进多选：当前选中的那一个分P
        startDownload(st_.selectedPage, qn, aq, false);
        return;
    }

    std::vector<int> idxs;
    for (size_t i = 0; i < st_.pickSel.size(); ++i) {
        if (st_.pickSel[i]) idxs.push_back(static_cast<int>(i));
    }
    if (idxs.empty()) {
        st_.toast(L"请至少选择一个视频");
        return;
    }
    if (idxs.size() == 1) {
        // 只勾了一个：按单视频处理，别给它套「合集_」目录
        const PickItem& p = st_.pickItems[idxs.front()];
        st_.selectedPage = p.page > 0 ? p.page - 1 : 0;
        startDownload(st_.selectedPage, qn, aq, false);
        return;
    }
    startDownloadMulti(idxs, qn, aq, false);
}

void Shell::startDownloadMulti(const std::vector<int>& pickIdx, int qn, int audioQn, bool audioOnly) {
    // 不再要求 pickMode：调用方（多选页/结果卡）可能已经把 pickMode 收掉了，
    // 这里只看有没有活可干。
    if (!st_.video || pickIdx.empty()) return;
    VideoInfo vi = *st_.video;
    auto& cfg = Settings::get();
    std::wstring root = cfg.downDirectory.empty() ? Settings::defaultDownDirectory() : cfg.downDirectory;

    // 整个批次共用一个目录：合集_<时间>_<标题>
    std::string batchTitle = vi.seasonTitle.empty() ? vi.title : vi.seasonTitle;
    std::string folderName = sanitizeFileName(
        "合集_" + nowStamp(true) + "_" + sanitizeFileName(batchTitle, 120), 199);
    std::wstring folder = root + L"\\" + u82ws(folderName);
    CreateDirectoryW(folder.c_str(), nullptr);

    struct One { std::string bvid; int64_t cid; std::string title; int page = 1;
                 std::string cover; int64_t pubdate = 0; std::string desc; int duration = 0; };
    std::vector<One> ones;
    for (int i : pickIdx) {
        if (i < 0 || i >= (int)st_.pickItems.size()) continue;
        const PickItem& p = st_.pickItems[i];
        if (p.cid <= 0) continue;
        ones.push_back(One{ p.bvid.empty() ? vi.bvid : p.bvid, p.cid, p.title, p.page,
                            p.cover.empty() ? vi.cover : p.cover,
                            p.pubdate > 0 ? p.pubdate : vi.pubdate,
                            p.desc.empty() ? vi.desc : p.desc,
                            p.duration });
    }
    if (ones.empty()) return;

    const int total = (int)ones.size();
    const std::string ck = ws2u8(Settings::get().cookie);

    // 每集各自一个后台任务：取流 + 入队。串行获取，避免一次打太多 playurl。
    runAsync([this, vi, ones, folder, qn, audioQn, audioOnly, total, ck] {
        int queued = 0;
        for (const auto& o : ones) {
            std::string bvid = o.bvid.empty() ? vi.bvid : o.bvid;
            PlayInfo pi = getPlayInfo(bvid, o.cid, qn, audioQn);
            if (audioOnly ? pi.audios.empty() : pi.videos.empty()) {
                logf("multi: getPlayInfo failed bvid=%s cid=%lld err=%s",
                     bvid.c_str(), (long long)o.cid, pi.error.c_str());
                continue;
            }
            const StreamTrack* v = nullptr;
            for (auto& t : pi.videos) if (!t.isAv1 && !t.isHevc) { v = &t; break; }
            if (!v) for (auto& t : pi.videos) if (!t.isAv1) { v = &t; break; }
            if (!v && !pi.videos.empty()) v = &pi.videos.front();
            const StreamTrack* a = pi.audios.empty() ? nullptr : &pi.audios.front();

            DownloadTask t;
            t.bvid        = bvid;
            t.cid         = o.cid;
            t.page        = o.page;
            t.pageCount   = total;
            t.title       = o.title;
            t.outName     = o.title.empty() ? sanitizeFileName(bvid + "-" + std::to_string(o.cid))
                                            : sanitizeFileName(std::to_string(o.page) + "-" + sanitizeFileName(o.title, 150), 190);
            t.folder      = folder;
            t.videoUrl    = v ? v->baseUrl : std::string();
            t.audioUrl    = a ? a->baseUrl : std::string();
            t.videoCodec  = v ? v->codecs : std::string();
            t.audioCodec  = a ? a->codecs : "";
            t.cookie      = ck;
            t.qn          = v ? (int)v->id : 0;
            t.audioQn     = a ? (int)a->id : 0;
            t.audioOnly   = audioOnly;
            t.deleteParts = true;

            t.cover      = o.cover.empty() ? vi.cover : o.cover;
            t.desc       = o.desc.empty() ? vi.desc : o.desc;
            t.pubdate    = o.pubdate > 0 ? o.pubdate : vi.pubdate;
            // 合集每集自己的时长在 arc.duration；分P 在 pages[].duration。
            // 两处都没有才退回合集总时长。
            t.duration   = o.duration > 0 ? o.duration : vi.duration;
            t.videoBytes = v ? v->size : 0;
            t.audioBytes = a ? a->size : 0;

            Downloader::get().stage(t);
            ++queued;

            // 每入队一条就刷一次界面，用户能立刻看到进度增长
            postUi([this, queued, total] {
                st_.toast(L"已加入待下载 " + std::to_wstring(queued) + L" / "
                          + std::to_wstring(total));
                dirty_ = true;
            });
        }
        postUi([this, queued] {
            if (queued == 0) {
                st_.toast(L"没有可下载的选集");
            } else {
                st_.toast(L"已加入 " + std::to_wstring(queued)
                          + L" 个任务，挑好画质后点「开始下载」");
                st_.page = PageId::Download;
                st_.dlTab = 0;             // 落在「待下载」，别直接跳去下载中
                st_.selectedTask = -1;
            }
            dirty_ = true;
        });
    });
}

void Shell::applyTaskQuality(int taskId, int qn, int audioQn) {
    DownloadTask cur;
    if (!Downloader::get().snapshotOf(taskId, cur)) return;
    if (cur.state != TaskState::Queued && cur.state != TaskState::Paused) return;

    const int newQn  = qn      > 0 ? qn      : cur.qn;
    const int newAq  = audioQn > 0 ? audioQn : cur.audioQn;
    if (newQn == cur.qn && newAq == cur.audioQn) return;

    // 先记下意图（清空旧地址，等下面重新取流回填），再后台解析
    Downloader::get().setQuality(taskId, newQn, newAq);

    const std::string bvid  = cur.bvid;
    const int64_t     cid   = cur.cid;
    const bool        onlyA = cur.audioOnly;
    const std::string ck    = cur.cookie.empty() ? ws2u8(Settings::get().cookie) : cur.cookie;

    runAsync([this, taskId, bvid, cid, newQn, newAq, onlyA, ck] {
        PlayInfo pi = getPlayInfo(bvid, cid, newQn, newAq);
        if (onlyA ? pi.audios.empty() : pi.videos.empty()) {
            logf("setQuality: getPlayInfo failed bvid=%s cid=%lld err=%s",
                 bvid.c_str(), (long long)cid, pi.error.c_str());
            postUi([this] { st_.toast(L"切换失败：取流失败"); });
            return;
        }
        const StreamTrack* v = nullptr;
        for (auto& t : pi.videos) if (!t.isAv1 && !t.isHevc) { v = &t; break; }
        if (!v) for (auto& t : pi.videos) if (!t.isAv1) { v = &t; break; }
        if (!v && !pi.videos.empty()) v = &pi.videos.front();
        const StreamTrack* a = pi.audios.empty() ? nullptr : &pi.audios.front();

        Downloader::get().updateResolved(taskId,
                                         v ? v->baseUrl : std::string(),
                                         a ? a->baseUrl : std::string(),
                                         v ? v->codecs : std::string(),
                                         a ? a->codecs : std::string(),
                                         v ? (int)v->id : 0,
                                         a ? (int)a->id : 0,
                                         v ? v->size : 0,
                                         a ? a->size : 0);
        postUi([this] {
            st_.toast(L"已切换画质/音质");
            dirty_ = true;
        });
    });
}

// 放行「待下载」：先补齐被改画质清空的取流地址，再让它们真正开始。
// 分批原因：一次串行打太多 playurl 会被限流，这里也是串行取流。
void Shell::startStagedTasks(const std::vector<int>& ids) {
    struct Job { int id; std::string bvid; int64_t cid; int qn; int aq; bool onlyA; std::string ck; };
    std::vector<Job> need;      // 地址作废、必须重新取流的
    std::vector<int>  ready;    // 地址还在，直接放行
    const std::string defCk = ws2u8(Settings::get().cookie);

    const auto all = Downloader::get().snapshot();
    for (const auto& t : all) {
        if (t.state != TaskState::Queued || !t.staged) continue;
        if (!ids.empty() && std::find(ids.begin(), ids.end(), t.id) == ids.end()) continue;
        const bool hasV = t.audioOnly || !t.videoUrl.empty();
        // 没有音轨的视频（audioCodec 为空）本来就没有地址，不能当成「待补全」
        const bool hasA = t.audioCodec.empty() || !t.audioUrl.empty();
        if (hasV && hasA) {
            ready.push_back(t.id);
        } else {
            need.push_back(Job{ t.id, t.bvid, t.cid,
                                t.qn > 0 ? t.qn : Settings::get().videoQn,
                                t.audioQn > 0 ? t.audioQn : Settings::get().audioQn,
                                t.audioOnly,
                                t.cookie.empty() ? defCk : t.cookie });
        }
    }

    for (int id : ready) Downloader::get().startStaged(id);
    if (need.empty()) {
        if (!ready.empty()) {
            st_.toast(L"开始下载 " + std::to_wstring(ready.size()) + L" 个任务");
            dirty_ = true;
        }
        return;
    }

    const size_t total = need.size();
    runAsync([this, need, total] {
        int bad = 0;
        for (size_t i = 0; i < need.size(); ++i) {
            const Job& j = need[i];
            PlayInfo pi = getPlayInfo(j.bvid, j.cid, j.qn, j.aq);
            if (j.onlyA ? pi.audios.empty() : pi.videos.empty()) {
                logf("[start] getPlayInfo failed bvid=%s cid=%lld err=%s",
                     j.bvid.c_str(), (long long)j.cid, pi.error.c_str());
                ++bad;
                continue;
            }
            const StreamTrack* v = nullptr;
            for (auto& t : pi.videos) if (!t.isAv1 && !t.isHevc) { v = &t; break; }
            if (!v) for (auto& t : pi.videos) if (!t.isAv1) { v = &t; break; }
            if (!v && !pi.videos.empty()) v = &pi.videos.front();
            const StreamTrack* a = pi.audios.empty() ? nullptr : &pi.audios.front();

            Downloader::get().updateResolved(j.id,
                                             v ? v->baseUrl : std::string(),
                                             a ? a->baseUrl : std::string(),
                                             v ? v->codecs : std::string(),
                                             a ? a->codecs : std::string(),
                                             v ? (int)v->id : 0,
                                             a ? (int)a->id : 0,
                                             v ? v->size : 0,
                                             a ? a->size : 0);
            Downloader::get().startStaged(j.id);

            const int done = static_cast<int>(i + 1);
            const int tot  = static_cast<int>(total);
            postUi([this, done, tot] {
                st_.toast(L"开始下载 " + std::to_wstring(done) + L"/" + std::to_wstring(tot), 1.2);
                dirty_ = true;
            });
        }
        postUi([this, bad] {
            if (bad > 0) st_.toast(L"有 " + std::to_wstring(bad) + L" 个任务取流失败，其余已开始");
            dirty_ = true;
        });
    });
}

void Shell::applyBatchQuality(const std::vector<int>& ids, int qn, int audioQn) {
    if (ids.empty()) return;
    if (qn <= 0 && audioQn <= 0) return;

    // 逐条记录新意图（只对 Queued/Paused 生效），再统一串行重新取流
    struct Job { int id; std::string bvid; int64_t cid; int qn; int aq; bool onlyA; std::string ck; };
    std::vector<Job> jobs;
    jobs.reserve(ids.size());
    const std::string defCk = ws2u8(Settings::get().cookie);

    for (int id : ids) {
        DownloadTask cur;
        if (!Downloader::get().snapshotOf(id, cur)) continue;
        if (cur.state != TaskState::Queued && cur.state != TaskState::Paused) continue;
        const int nq = qn      > 0 ? qn      : cur.qn;
        const int na = audioQn > 0 ? audioQn : cur.audioQn;
        if (nq == cur.qn && na == cur.audioQn) continue;
        Downloader::get().setQuality(id, nq, na);
        jobs.push_back(Job{ id, cur.bvid, cur.cid, nq, na, cur.audioOnly,
                            cur.cookie.empty() ? defCk : cur.cookie });
    }
    if (jobs.empty()) return;

    const size_t total = jobs.size();
    runAsync([this, jobs, total] {
        int ok = 0, bad = 0;
        for (size_t i = 0; i < jobs.size(); ++i) {
            const Job& j = jobs[i];
            PlayInfo pi = getPlayInfo(j.bvid, j.cid, j.qn, j.aq);
            if (j.onlyA ? pi.audios.empty() : pi.videos.empty()) { ++bad; continue; }

            const StreamTrack* v = nullptr;
            for (auto& t : pi.videos) if (!t.isAv1 && !t.isHevc) { v = &t; break; }
            if (!v) for (auto& t : pi.videos) if (!t.isAv1) { v = &t; break; }
            if (!v && !pi.videos.empty()) v = &pi.videos.front();
            const StreamTrack* a = pi.audios.empty() ? nullptr : &pi.audios.front();

            Downloader::get().updateResolved(j.id,
                                             v ? v->baseUrl : std::string(),
                                             a ? a->baseUrl : std::string(),
                                             v ? v->codecs : std::string(),
                                             a ? a->codecs : std::string(),
                                             v ? (int)v->id : 0,
                                             a ? (int)a->id : 0,
                                             v ? v->size : 0,
                                             a ? a->size : 0);
            ++ok;
            const int done = static_cast<int>(i + 1);
            const int tot  = static_cast<int>(total);
            postUi([this, done, tot] {
                st_.toast(L"批量切换画质 " + std::to_wstring(done) + L"/" + std::to_wstring(tot), 1.2);
                dirty_ = true;
            });
        }
        postUi([this, ok, bad] {
            std::wstring msg = L"批量切换完成：" + std::to_wstring(ok) + L" 项";
            if (bad > 0) msg += L"，" + std::to_wstring(bad) + L" 项取流失败";
            st_.toast(msg);
            dirty_ = true;
        });
    });
}

void Shell::applyBatchMode(const std::vector<int>& ids, bool audioOnly) {
    if (ids.empty()) return;

    struct Job { int id; std::string bvid; int64_t cid; int qn; int aq; std::string ck; };
    std::vector<Job> jobs;
    const std::string defCk = ws2u8(Settings::get().cookie);

    for (int id : ids) {
        DownloadTask cur;
        if (!Downloader::get().snapshotOf(id, cur)) continue;
        if (cur.state != TaskState::Queued && cur.state != TaskState::Paused) continue;
        if (cur.audioOnly == audioOnly) continue;
        Downloader::get().setAudioOnly(id, audioOnly);
        jobs.push_back(Job{ id, cur.bvid, cur.cid,
                            cur.qn > 0 ? cur.qn : Settings::get().videoQn,
                            cur.audioQn > 0 ? cur.audioQn : Settings::get().audioQn,
                            cur.cookie.empty() ? defCk : cur.cookie });
    }
    if (jobs.empty()) return;

    const size_t total = jobs.size();
    runAsync([this, jobs, total, audioOnly] {
        int ok = 0, bad = 0;
        for (size_t i = 0; i < jobs.size(); ++i) {
            const Job& j = jobs[i];
            PlayInfo pi = getPlayInfo(j.bvid, j.cid, j.qn, j.aq);
            if (pi.audios.empty()) { ++bad; continue; }

            const StreamTrack* v = nullptr;
            if (!audioOnly) {
                for (auto& t : pi.videos) if (!t.isAv1 && !t.isHevc) { v = &t; break; }
                if (!v) for (auto& t : pi.videos) if (!t.isAv1) { v = &t; break; }
                if (!v && !pi.videos.empty()) v = &pi.videos.front();
            }
            const StreamTrack* a = &pi.audios.front();

            Downloader::get().updateResolved(j.id,
                                             v ? v->baseUrl : std::string(),
                                             a ? a->baseUrl : std::string(),
                                             v ? v->codecs : std::string(),
                                             a ? a->codecs : std::string(),
                                             v ? (int)v->id : 0,
                                             a ? (int)a->id : 0,
                                             v ? v->size : 0,
                                             a ? a->size : 0);
            ++ok;
            const int done = static_cast<int>(i + 1);
            const int tot  = static_cast<int>(total);
            postUi([this, done, tot] {
                st_.toast(L"批量切换模式 " + std::to_wstring(done) + L"/" + std::to_wstring(tot), 1.2);
                dirty_ = true;
            });
        }
        postUi([this, ok, bad, audioOnly] {
            std::wstring msg = audioOnly ? L"已切成仅音频：" : L"已切回视频：";
            msg += std::to_wstring(ok) + L" 项";
            if (bad > 0) msg += L"，" + std::to_wstring(bad) + L" 项取流失败";
            st_.toast(msg);
            dirty_ = true;
        });
    });
}

void Shell::applyBatchExtras(const std::vector<int>& ids, uint32_t mask,
                             const SubtitleOpts& subOpts) {
    if (ids.empty() || mask == 0) return;

    // 先把勾选记到任务的 extras 上，再逐条后台补产物
    std::vector<DownloadTask> targets;
    for (int id : ids) {
        DownloadTask cur;
        if (!Downloader::get().snapshotOf(id, cur)) continue;
        // 产物按任务目录落盘，运行中的任务文件还没写完，跳过
        if (cur.state == TaskState::Running || cur.state == TaskState::Merging) continue;
        targets.push_back(std::move(cur));
    }
    if (targets.empty()) {
        st_.toast(L"没有可操作的任务（下载中的请等它结束）");
        return;
    }

    const size_t total = targets.size();
    runAsync([this, targets, mask, total, subOpts] {
        int ok = 0;
        std::wstring firstErr;
        for (size_t i = 0; i < targets.size(); ++i) {
            std::string err;
            const bool r = saveAllExtras(targets[i], mask, &err, subOpts);
            if (r) ++ok;
            else if (firstErr.empty() && !err.empty()) firstErr = u82ws(err);
            const int done = static_cast<int>(i + 1);
            const int tot  = static_cast<int>(total);
            postUi([this, done, tot] {
                st_.toast(L"补下载项 " + std::to_wstring(done) + L"/" + std::to_wstring(tot), 1.0);
                dirty_ = true;
            });
        }
        postUi([this, ok, firstErr] {
            std::wstring msg = L"批量补下载完成：" + std::to_wstring(ok) + L" 项成功";
            if (!firstErr.empty()) msg += L"（首条失败：" + firstErr + L"）";
            st_.toast(msg, 4.0);
            dirty_ = true;
        });
    });
}

void Shell::refreshUser() {
    std::string ck = ws2u8(Settings::get().cookie);
    runAsync([this, ck] {
        UserNav nav = getUserNav(ck);
        postUi([this, nav] {
            st_.user.ok = nav.ok;
            st_.user.isLogin = nav.isLogin;
            st_.user.uname = nav.uname;
            st_.user.face = nav.face;
            st_.user.mid = nav.mid;
            st_.user.vipStatus = nav.vipStatus;
            if (nav.isLogin) st_.toast(L"欢迎" + u82ws(nav.uname) + L"，祝你开心。");
            dirty_ = true;
        });
    });
}

void Shell::beginLogin() {
    // 复位轮询闸门：否则上一次的 in-flight 标志会永久卡住后续所有轮询
    loginPolling_ = false;
    loginSeq_++;
    const uint64_t seq = loginSeq_;

    st_.loginState = 1;
    st_.loginError.clear();
    st_.loginQrKey.clear();
    st_.loginQrPath.clear();
    dirty_ = true;

    runAsync([this, seq] {
        QrLogin q = qrGenerate();
        // 期间用户又点了一次 → 这次结果作废，避免旧结果覆盖新状态
        if (seq != loginSeq_) return;
        if (!q.error.empty() || q.qrcodeKey.empty()) {
            std::string e = q.error.empty() ? "获取二维码失败" : q.error;
            postUi([this, seq, e] {
                if (seq != loginSeq_) return;
                st_.loginState = 5;
                st_.loginError = e;
                dirty_ = true;
            });
            return;
        }
        // 每次换一个文件名：Graphics 的图片缓存按路径 key，路径不变就永远拿第一张旧图。
        // 顺带清掉上一张，避免连点刷新在配置目录里堆几百个 117KB 的 png。
        std::wstring dir = appDataDir();
        if (seq > 1) {
            std::wstring old = dir + L"\\login_qr_" + u82ws(std::to_string(seq - 1)) + L".png";
            ::DeleteFileW(old.c_str());
        }
        std::wstring p = dir + L"\\login_qr_" + u82ws(std::to_string(seq)) + L".png";
        bool ok = qrSavePng(q.url, p);
        postUi([this, seq, q, p, ok] {
            if (seq != loginSeq_) return;
            st_.loginQrKey = u82ws(q.qrcodeKey);
            st_.loginQrPath = ok ? p : std::wstring();
            st_.loginState = 1;
            lastPollLogin_ = 0.0;      // 立刻允许第一次轮询
            loginPolling_ = false;
            dirty_ = true;
        });
    });
}

// 由 tick() 驱动，每 1.8s 一次；网络调用在后台线程
void Shell::pollLogin() {
    if (st_.loginQrKey.empty() || loginPolling_) return;
    loginPolling_ = true;
    std::wstring key = st_.loginQrKey;
    const uint64_t seq = loginSeq_;
    runAsync([this, key, seq] {
        QrPollResult r = qrPoll(ws2u8(key));
        postUi([this, r, seq] {
            // 无论结果如何都要放闸；且只有当前那一轮登录的结果才处理
            loginPolling_ = false;
            if (seq != loginSeq_) { dirty_ = true; return; }
            if (!r.error.empty()) {
                st_.loginState = 5;
                st_.loginError = r.error;
                dirty_ = true;
                return;
            }
            switch (r.code) {
            case 0: {
                // 双保险：qrPoll 已经拦了「code=0 但没 cookie」，这里再拦一次。
                // 登录态是本地唯一凭证，绝不能被一个空串覆盖掉。
                if (r.cookie.empty()) {
                    logf("[login] success reported with empty cookie, ignored");
                    st_.loginState = 5;
                    st_.loginError = "登录返回为空，请重试";
                    break;
                }
                auto& c = Settings::get();
                c.cookie = u82ws(r.cookie);
                c.buid   = u82ws(cookieValueOf(r.cookie, "DedeUserID"));
                c.save();
                httpGlobalCookie(r.cookie);
                st_.loginState = 3;
                st_.loginQrPath.clear();   // 成功后不再需要二维码
                st_.toast(L"登录成功");
                logf("[login] saved cookie len=%zu buid=%s", r.cookie.size(), c.buid.c_str());
                refreshUser();
                break;
            }
            case 86101: st_.loginState = 1; break;   // 未扫码
            case 86090: st_.loginState = 2; break;   // 已扫码待确认
            case 86038: st_.loginState = 4; st_.toast(L"二维码已过期，请重新获取"); break;
            default:    st_.loginState = 5; st_.loginError = r.message; break;
            }
            dirty_ = true;
        });
    });
}

void Shell::logout() {
    auto& c = Settings::get();
    c.cookie.clear();
    c.buid.clear();
    c.save();
    httpGlobalCookie("");
    st_.user = UserNav{};
    st_.loginState = 0;
    st_.loginQrPath.clear();
    st_.toast(L"已退出登录");
    dirty_ = true;
}

void Shell::applySettings() {
    auto& c = Settings::get();
    c.save();
    Downloader::get().setMaxConcurrent(c.maxDownCount);
    theme::setDark(c.darkTheme);
    st_.dark = c.darkTheme;
    dirty_ = true;
}

void Shell::checkUpdate() {
    if (st_.updChecking) return;
    // 立刻消费这次点击：immediate-mode 的按钮不消费输入，一旦某帧的
    // mouseReleased 没被及时清掉（隐藏窗口不产生 WM_PAINT 就会这样），
    // 同一个点击会在后续每一帧继续命中，把 GitHub 当轮询接口刷。
    in_.mouseReleased = false;
    in_.relMx = in_.relMy = -1.0f;
    // 再加一层防抖：一秒内重复点只算一次
    const double now = UI::nowSeconds();
    if (now - lastUpdStart_ < 1.0) return;
    lastUpdStart_    = now;
    st_.updChecking  = true;
    st_.updTip.clear();
    dirty_ = true;
    runAsync([this] {
        const auto& cfg = Settings::get();
        UpdateInfo u = bd::checkUpdate(ws2u8(cfg.updateFeed));
        postUi([this, u] {
            st_.updChecking = false;
            st_.updNewer = u.newerThan(BD_VERSION);
            st_.updUrl = u82ws(u.url);
            st_.ffmpegUrl = u82ws(u.ffmpegUrl);   // 可能在飞书/version.json 里登记了直链
            if (!u.ok) {
                st_.updTip = L"检查失败：" + u82ws(u.error.empty() ? std::string("网络错误") : u.error);
            } else if (st_.updNewer) {
                st_.updTip = L"发现新版本 " + u82ws(u.serverVersion) + L"（当前 " +
                             u82ws(BD_VERSION) + L"）";
            } else {
                st_.updTip = L"已是最新版本（" + u82ws(u.serverVersion) + L"）";
            }
            logf("[update] ui tip set, source=%s newer=%d", u.source.c_str(), st_.updNewer ? 1 : 0);
            if (u.ok && !u.notes.empty()) st_.toast(u82ws(u.notes), 4.0);
            dirty_ = true;
        });
    });
}

void Shell::openFfmpegPage() {
    // ffmpeg 下载页。这里放**页面**不放 zip 直链：让用户自己在页面上选
    // 本站精简包（1.2MB，够混流）还是完整版（80~160MB，走 gyan.dev / BtbN）。
    // 程序不替用户决定下哪个，也不自己下载解压。
    //
    // 这个值是**新装用户**点按钮时唯一会走到的地址（st_.ffmpegUrl 只有点过
    // 「检查更新」才会被填上，由飞书更新文档里的 ffmpeg-url 标记决定）。
    constexpr const wchar_t* kFfmpegPage =
        L"https://laixinquan.github.io/bilidown-ce/download/ffmpeg/";

    std::wstring url = st_.ffmpegUrl;
    if (url.empty()) url = kFfmpegPage;
    // 登记的是 http(s) 页面才认；飞书那份文档是人手维护的，填错/填成别的协议时
    // 宁可退回内置页，也不要让 ShellExecuteW 去执行一个乱七八糟的东西。
    const bool looksLikePage = url.rfind(L"https://", 0) == 0 || url.rfind(L"http://", 0) == 0;
    if (!looksLikePage) {
        logf("[ffmpeg] 登记的地址不是 http(s)，忽略：%s", ws2u8(url).c_str());
        url = kFfmpegPage;
    }
    logf("[ffmpeg] 打开下载页：%s", ws2u8(url).c_str());
    openUrl(url);
}

void Shell::openFolder(const std::wstring& path) {
    // 关键：ShellExecuteW 会同步处理消息（含 WM_PAINT），嵌套重入 render()。
    // 这时本帧的 mouseReleased 还没被 clearFrameInput 清掉，同一个点击会被
    // 重复命中，一次点击弹出 2~3 个窗口/网页。开新东西之前先把一次性输入吃掉。
    clearFrameInput();
    ShellExecuteW(nullptr, L"open", L"explorer.exe", (L"\"" + path + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}

void Shell::openUrl(const std::wstring& url) {
    clearFrameInput();   // 同上：防 ShellExecuteW 重入导致重复打开
    ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

} // namespace bd