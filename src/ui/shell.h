#pragma once
#include "core/base.h"
#include "ui/d2d.h"
#include "ui/theme.h"
#include "ui/widgets.h"
#include "ui/pages.h"
#include "core/settings.h"
#include "dl/extras.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace bd {

class Shell {
public:
    bool create(HINSTANCE hinst, int nCmdShow);
    int  run();
    void shutdown();

    static Shell& get();
    HWND hwnd() const { return hwnd_; }
    Graphics& gfx() { return gfx_; }
    AppState& state() { return st_; }
    Settings& cfg() { return Settings::get(); }

    // 副作用
    void startParse(const std::wstring& input);
    void startDownload(int pageIndex, int qn, int audioQn, bool audioOnly);
    void startDownloadMulti(const std::vector<int>& pickIdx, int qn, int audioQn, bool audioOnly);
    // 把 pickItems 里勾选的（或多选时的全部）按设置里的默认画质/音质放进「待下载」。
    // 单条走单视频命名，多条走合集命名。
    void enqueuePicked();
    void applyTaskQuality(int taskId, int qn, int audioQn);   // 卡片下拉框改画质/音质后重新取流
    // 把「待下载」放行开始下载：地址被改画质清空的任务会先重新取流。
    // ids 为空表示放行全部 staged 任务。
    void startStagedTasks(const std::vector<int>& ids);
    // 批量面板：对一批「待下载」任务统一改画质/音质/仅音频，再统一补下载项
    void applyBatchQuality(const std::vector<int>& ids, int qn, int audioQn);
    void applyBatchMode(const std::vector<int>& ids, bool audioOnly);
    void applyBatchExtras(const std::vector<int>& ids, uint32_t mask,
                          const SubtitleOpts& subOpts = SubtitleOpts{});
    void refreshUser();
    void beginLogin();
    void pollLogin();
    void logout();
    void applySettings();
    void checkUpdate();                                  // 后台查 latest.yml，只提示不自动装
    // 「下载 ffmpeg」：用浏览器打开下载页，程序不自己下（页面上让用户选精简包或完整版）
    void openFfmpegPage();
    void openFolder(const std::wstring& path);
    void openUrl(const std::wstring& url);
    void setPage(PageId p);
    void invalidate() { dirty_ = true; }
    void quitApp();                             // 真正退出（托盘「退出」走这里）
    void postUi(std::function<void()> fn);      // 从工作线程切回 UI 线程执行
    void runAsync(std::function<void()> fn);    // 在后台线程执行（网络/IO 一律走这里）
    double now() const { return lastTick_; }

    // 布局
    RectF titleBarRect() const;
    RectF menuRect() const;
    RectF bodyRect() const;
    float dpi() const { return dpi_; }

    // Win32
    static LRESULT CALLBACK wndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handleMessage(HWND, UINT, WPARAM, LPARAM);

private:
    void render();
    void tick();                         // 60ms 定时推进：动画 / 二维码轮询 / 进度刷新
    void fillPickItems(const VideoInfo& vi, int focusPage = 0, const std::string& focusBvid = {});   // 解析成功后建多选条目（合集/多分P）；默认只选中链接对应的那一集
    void drawTitleBar();
    void drawLeftMenu();
    void drawToast();
    void pumpUiQueue();
    void clearFrameInput();   // 清一次性输入（render 末尾与早退路径共用）
    void onClipboardText(const std::wstring& text);   // 剪贴板里出现 B 站链接时自动填入

    static constexpr UINT_PTR kTickTimer = 1;

    HWND hwnd_ = nullptr;
    HINSTANCE hinst_ = nullptr;
    Graphics gfx_;
    AppState st_;
    InputState in_;
    bool dirty_ = true;
    bool running_ = true;
    // 重入保护：ShellExecuteW / MessageBoxW 这类调用会同步泵消息，嵌套进 WM_PAINT，
    // 而本帧的 mouseReleased 还没被 clearFrameInput 清掉，会让同一个点击命中多次
    // （表现：点一次按钮弹出 2~3 个网页）。render 进门先看这个标志。
    bool inRender_ = false;
    bool allowClose_ = false;                    // false 时 WM_CLOSE 只隐藏到托盘
    float dpi_ = 1.0f;
    float scrollSearch_ = 0, scrollDownload_ = 0, scrollSetting_ = 0;

    std::mutex qMutex_;
    std::vector<std::function<void()>> uiQueue_;

    // 后台任务线程池（网络/IO 不占 UI 线程）
    std::mutex              poolMutex_;
    std::condition_variable poolCv_;
    std::vector<std::thread> pool_;
    std::deque<std::function<void()>> poolQueue_;
    bool poolStop_ = false;

    double lastTick_ = 0.0;
    double lastPollLogin_ = 0.0;
    bool   loginPolling_ = false;
    uint64_t loginSeq_ = 0;      // 每次「获取/刷新二维码」自增，用于丢弃过期回调

    // 任务列表落盘节流
    double   lastSaveMs_ = 0.0;
    uint64_t saveSig_ = 0;       // 任务数 + Done 数 + 各 id 的 state 求和

    // 更新检查节流：按钮可能在一帧内被重复命中（immediate-mode 不消费输入），
    // 光靠 updChecking 闸门挡不住「请求已返回、标记已落」之后的连点。
    double lastUpdStart_ = -100.0;

    // 拖拽移动窗口
    bool  dragging_ = false;
    POINT dragStart_{};

    // 剪贴板监听：窗口重新获得焦点时对比剪贴板，出现新的 B 站链接就填进搜索框
    std::wstring lastClip_ = L"placeholder-never-matches";
    double       lastClipCheck_ = 0.0;
};

} // namespace bd