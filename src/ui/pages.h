#pragma once
#include "core/base.h"
#include "ui/d2d.h"
#include "ui/widgets.h"
#include "bili/model.h"
#include "dl/downloader.h"
#include "bili/api.h"

namespace bd {

enum class PageId { Search, Download, Account, Setting };

// 解析结果里的「可下载条目」：分P 的一集，或合集里的一集
struct PickItem {
    std::string bvid;      // 合集里每集有自己的 bvid
    int64_t     cid  = 0;
    int         page = 1;  // 显示用序号
    std::string title;
    int         duration = 0;
    std::string cover;     // 单集封面（合集每集不同；分P 复用主封面）
    int64_t     pubdate = 0;
    std::string desc;
};

struct AppState {
    PageId page = PageId::Search;
    bool dark = false;

    // 搜索页
    std::wstring searchInput;
    std::wstring searchTip = L"粘贴 B 站链接或输入 BV 号，回车开始解析";
    bool    parsing = false;
    std::string parseError;
    std::shared_ptr<VideoInfo> video;         // 解析结果
    std::vector<PlayInfo> playCache;          // 每 P 的流信息
    int selectedPage = 0;
    double parseStartedAt = 0;

    // 多选列表（分P / 合集）
    std::vector<PickItem> pickItems;
    std::vector<char>     pickSel;            // 1 = 选中
    bool  pickMode = false;                   // 当前显示多选列表
    float pickScroll = 0.0f;
    int   pickCount() const {
        int n = 0;
        for (char c : pickSel) if (c) ++n;
        return n;
    }
    bool pickAllSelected() const {
        return !pickSel.empty() && pickCount() == static_cast<int>(pickSel.size());
    }
    void pickReset() {
        pickItems.clear();
        pickSel.clear();
        pickMode = false;
        pickScroll = 0.0f;
    }


    // 登录
    UserNav user;
    std::wstring loginQrPath;                 // 本地二维码 png 路径
    std::wstring loginQrKey;
    int loginState = 0;                       // 0 未登录 1 等待扫码 2 已扫待确认 3 成功 4 过期 5 出错
    std::string loginError;

    // 下载页
    std::vector<int> taskIds;
    int selectedTask = -1;
    int dlTab = 2;                            // 0 待下载 / 1 下载中 / 2 已下载（默认看已完成）
    std::vector<int> dlSel;                   // 批量操作勾选的 task id（仅「待下载」tab 用）
    bool  dlSelAll = false;                   // 表头「全选」态
    bool  batchOpen = false;                  // 批量面板是否展开
    bool  batchJustOpened = false;            // 打开面板那一帧要吞掉残留的 mouseReleased

    bool dlSelHas(int id) const {
        for (int v : dlSel) if (v == id) return true;
        return false;
    }
    void dlSelToggle(int id) {
        for (size_t i = 0; i < dlSel.size(); ++i) {
            if (dlSel[i] == id) { dlSel.erase(dlSel.begin() + static_cast<long long>(i)); return; }
        }
        dlSel.push_back(id);
    }
    void dlSelClear() { dlSel.clear(); dlSelAll = false; }

    // 设置页
    bool settingsDirty = false;
    bool showToast = false;
    std::wstring toastText;
    double toastUntil = 0;

    // 关于弹窗（托盘「关于」/ 任意位置触发）
    bool aboutOpen = false;

    // 首屏许可协议。eulaScroll 是正文滚动量（条款长，得能翻）。
    bool  eulaOpen = false;
    float eulaScroll = 0.0f;

    // 检查更新（设置页信息区）
    bool updChecking = false;
    bool updNewer = false;
    std::wstring updTip;
    std::wstring updUrl;         // 新版本发布页（GitHub release），空则不显示按钮
    std::wstring ffmpegUrl;      // ffmpeg 下载页地址（检查更新时顺带记下，空则用内置页）

    std::wstring ffmpegMsg;      // ffmpeg 那一行的提示（导入失败等原因）

    void toast(std::wstring msg, double seconds = 2.5) {
        toastText = std::move(msg);
        showToast = true;
        toastUntil = UI::nowSeconds() + seconds;
    }
};

// 各页面绘制 + 交互，返回需要执行的副作用（由 Shell 消费）
class Shell;

struct PageContext {
    Shell& shell;
    Graphics& g;
    UI& ui;
    AppState& st;
    RectF body;        // 内容区（去掉标题栏和左侧菜单）
};

void drawSearchPage(PageContext& ctx);
void drawDownloadPage(PageContext& ctx);
void drawAccountPage(PageContext& ctx);
void drawSettingPage(PageContext& ctx);

// ---- 下载页的下拉框（音质/画质）
// 展开状态需要跨帧存活，所以放在 pages.cpp 的静态表里，这里只暴露接口。
struct ComboSlot {
    std::string id;            // 唯一 key：dl-aq-<taskId> / dl-vq-<taskId>
    int         taskId = 0;
    int         kind = 0;      // 0 = 画质, 1 = 音质
    RectF       box;
    bool        enabled = true;
    std::vector<std::wstring> items;
    std::vector<int>          values;   // 与 items 一一对应（qn / audioQn）
    int         sel = 0;
};

// 绘制一个下拉框。返回 -1 表示没变化，否则返回选中项对应的 values[i]。
int comboBox(UI& ui, Graphics& g, const ComboSlot& s);

// 把当前展开的浮层画到最上层（必须在页面所有卡片之后调用）
void comboPopups(PageContext& ctx);

// 附加产物勾选位（dlpage.cpp 维护，批量面板要读写同一张表）
uint32_t extrasOf(int taskId);
void     setExtras(int taskId, uint32_t v);
void     eraseExtras(int taskId);

// 关掉所有浮层（切页时调用）
void comboClose();

// 让设置页下次重探 ffmpeg：下载完成、导入外部 ffmpeg.exe 之后调用。
// 探测结果在 pages.cpp 里缓存着（每帧查文件系统太浪费），新增/换掉 exe 后
// 必须显式作废，否则界面还显示「未找到」。
void ffmpegCacheInvalidate();

// 关于弹窗：半透明遮罩 + 居中卡片。不依赖具体页面，画在 render() 最上层。
void drawAboutDialog(PageContext& ctx);

// 批量面板：对「待下载」里勾选的任务统一改画质/音质、或追加下载项。
// 同样画在 render() 最上层（在 comboPopups 之后）。
void drawBatchDialog(PageContext& ctx);

// 首屏许可协议。返回 true 表示这一帧用户点了「同意」（调用方负责落盘 +
// 放行）；条款正文在 euladlg.cpp 里，改条款就把 kEulaVersion 加一。
//
// 这个对话框是**阻断式**的：画在最上层，不接受遮罩点击关闭，右上角没有叉，
// 只有「同意并继续」和「退出」两个出口。
bool drawEulaDialog(PageContext& ctx);

} // namespace bd