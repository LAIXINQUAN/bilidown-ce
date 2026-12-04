// ui/euladlg.cpp —— 首屏许可协议
//
// 为什么单独成一个文件：这段 UI 是阻断式的（必须点「同意」才能进主界面），
// 逻辑和普通页面/浮层不一样，混进 pages.cpp 会让那个已经有 1000 多行的文件
// 更难读。
//
// 交互约定：
//   * 正文区可滚动（滚轮 + 右侧滚动条），条款长的时候能看完；
//   * 「同意并继续」在滚到底之前是禁用态 —— 不是为了限制用户，而是避免
//     一路无脑点过去（GitHub/VS Code 的同类弹窗也是这个做法）；
//   * 「退出」直接关进程，不给「稍后再说」这种出口，否则等于没拦；
//   * 点遮罩空白处不关闭，这是有意的。
#include "ui/pages.h"
#include "ui/shell.h"
#include "ui/theme.h"
#include "core/log.h"
#include "core/settings.h"

namespace bd {

namespace {

constexpr wchar_t kFont[] = L"Microsoft YaHei UI";

constexpr float kCardW   = 620.0f;
constexpr float kCardH   = 520.0f;
constexpr float kPadX    = 32.0f;
constexpr float kPadY    = 26.0f;
constexpr float kRadius  = 12.0f;
constexpr float kBodyTop = 74.0f;     // 正文起点（标题 + 摘要之下）

// 条款正文。纯文本，靠 \n 分段 —— 这个 UI 没有富文本排版，别塞 Markdown。
//
// 措辞原则：写清楚「做什么」而不是喊口号。用户真正会问的是「它联网吗」
// 「它记我什么」「我下载的东西归谁」，这三件事必须正面回答。
const wchar_t* kEulaBody =
L"一、这是什么\n"
L"bilidown-ce（以下简称「本软件」）是一个开源的哔哩哔哩视频下载工具，"
L"源代码以 MIT 许可证发布。它运行在你自己的电脑上，不提供任何在线服务。\n"
L"\n"
L"二、软件做什么、不做什么\n"
L"· 本软件只读取你主动粘贴或拖入的链接所对应的公开视频信息，并按你的指令"
L"把视频下载到你自己指定的目录。\n"
L"· 本软件不上传、不转发、不托管任何文件。你下载的内容只存在于你的硬盘上。\n"
L"· 本软件不收集个人身份信息，不申请开机自启，不修改系统设置，"
L"不安装后台服务，不读取与下载无关的文件。\n"
L"· 本软件不发起任何统计、埋点或崩溃上报请求。日志只写在本地，"
L"位置在 %APPDATA%\\bilidown-native\\bilidown.log。\n"
L"\n"
L"三、联网说明\n"
L"本软件运行时只会连接以下几类地址，用途都是完成你发起的下载：\n"
L"· api.bilibili.com、passport.bilibili.com：查询视频信息、登录状态；\n"
L"· *.bilivideo.com、*.hdslb.com：下载视频流和封面；\n"
L"· 你在设置页手动点击「检查更新」时，才会访问更新地址。\n"
L"除此之外没有任何后台连接。你可以用防火墙或抓包工具自行验证。\n"
L"\n"
L"四、本地保存的数据\n"
L"配置、登录 Cookie、下载任务列表保存在 %APPDATA%\\bilidown-native 目录下。\n"
L"如果你下载的是绿色版（exe 旁边有 portable.txt），这些文件改为保存在 exe 同目录的"
L" data 文件夹里，不写入系统任何其他位置。\n"
L"卸载时这些文件默认保留，除非你在卸载程序里主动勾选删除。\n"
L"其中 Cookie 用于代表你本人访问需要登录才能看的清晰度，"
L"它的效力等同于你在浏览器里的登录状态，请不要把这台电脑借给不信任的人。\n"
L"\n"
L"五、使用边界\n"
L"· 请只下载你有权访问、且允许保存的内容。\n"
L"· 请遵守哔哩哔哩的用户协议以及你所在地区的法律法规。\n"
L"· 下载内容仅供个人学习、研究和备份，请勿用于商业传播。\n"
L"· 因使用本软件产生的任何后果由使用者自行承担。作者不对第三方内容的"
L"版权状态作任何担保，也不提供任何形式的可用性保证。\n"
L"\n"
L"六、开源许可\n"
L"本软件源代码以 MIT 许可证发布，完整文本见仓库根目录的 LICENSE 文件。"
L"你可以自由使用、修改、分发，但需保留原始版权声明。\n"
L"本软件使用的第三方组件（如 FFmpeg）遵循其各自的许可证。\n"
L"\n"
L"七、条款变更\n"
L"如果这份说明有实质修改，会提升条款版本号，届时你在下次启动时会再次看到"
L"本页面并需要重新确认。\n"
L"\n"
L"点击下方「同意并继续」表示你已阅读、理解并接受上述内容。\n";

// 简单换行测量：把正文按最大宽度折成行，返回总高度和每个逻辑行的起点。
// D2D 的 DrawText 自带换行，但我们需要知道「滚到底了没有」，所以自己算。
struct Layout {
    std::vector<std::wstring> lines;
    float totalH = 0.0f;
    float lineH  = 0.0f;
};

Layout layoutBody(Graphics& g, const std::wstring& text, IDWriteTextFormat* f, float maxW) {
    Layout L;
    L.lineH = std::max(18.0f, g.lineHeight(L"Ag", f) + 5.0f);

    std::wstring para;
    auto flush = [&](const std::wstring& p) {
        if (p.empty()) { L.lines.push_back(L""); return; }
        std::wstring cur;
        for (size_t i = 0; i < p.size();) {
            // 按字（wchar_t）累加，中文没有词边界，按字符断行最稳
            cur.push_back(p[i]);
            if (g.textWidth(cur, f) > maxW && cur.size() > 1) {
                cur.pop_back();
                L.lines.push_back(cur);
                cur.assign(1, p[i]);
            }
            ++i;
        }
        if (!cur.empty()) L.lines.push_back(cur);
    };

    std::wstring cur;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'\n') { flush(cur); cur.clear(); }
        else cur.push_back(text[i]);
    }
    if (!cur.empty()) flush(cur);

    L.totalH = L.lines.size() * L.lineH;
    return L;
}

} // namespace

bool drawEulaDialog(PageContext& ctx) {
    Graphics& g   = ctx.g;
    AppState& st  = ctx.st;
    const auto& pal = theme::get(theme::isDark());
    const RectF body = ctx.body;

    // ---- 遮罩（比普通弹窗更重：这是阻断式）
    g.fillRect(body, theme::c(0x000000, 0.62f));

    // ---- 卡片
    float cw = std::min(kCardW, body.w - 48.0f);
    float ch = std::min(kCardH, body.h - 40.0f);
    RectF card = R(body.x + (body.w - cw) * 0.5f,
                   body.y + (body.h - ch) * 0.5f,
                   cw, ch);
    g.fillRound(card, theme::c(pal.cardBg), kRadius);
    g.strokeRound(card.shrink(0.5f), theme::c(pal.border), kRadius, 1.0f);

    float x = card.x + kPadX;
    float w = card.w - kPadX * 2;
    float y = card.y + kPadY;

    // ---- 标题
    auto* fTitle = g.fmt(kFont, 19.0f, 600, 0, 0);
    g.text(L"使用许可与隐私说明", R(x, y, w, 28.0f), fTitle, theme::c(pal.text));
    y += 30.0f;

    auto* fSub = g.fmt(kFont, 12.5f, 400, 0, 0);
    g.text(L"首次使用前请阅读以下内容。本软件在本地运行，不收集任何个人信息。",
           R(x, y, w, 20.0f), fSub, theme::c(pal.textMuted));
    y += 24.0f;

    // ---- 正文容器
    const float btnAreaH = 56.0f;
    RectF box = R(x, card.y + kBodyTop, w, card.h - kBodyTop - btnAreaH);
    g.fillRound(box, theme::c(pal.bgAlt), 8.0f);
    g.strokeRound(box.shrink(0.5f), theme::c(pal.borderLight), 8.0f, 1.0f);

    auto* fBody = g.fmt(kFont, 13.0f, 400, 0, 0);
    const float innerPad = 14.0f;
    const float textW = box.w - innerPad * 2 - 10.0f;   // 留出滚动条宽度
    static Layout cached;                                // 只在正文变化时重算
    static std::wstring cachedFor;
    if (cachedFor.empty()) {
        cachedFor = kEulaBody;
        cached = layoutBody(g, cachedFor, fBody, textW);
    }

    const float viewH = box.h - innerPad * 2;
    const float maxScroll = std::max(0.0f, cached.totalH - viewH);
    if (st.eulaScroll > maxScroll) st.eulaScroll = maxScroll;
    if (st.eulaScroll < 0.0f) st.eulaScroll = 0.0f;

    // 滚轮：指针在正文框内才吃，避免误滚整页
    const auto& in = ctx.ui.in;
    if (box.has(in.mx, in.my) && in.wheel != 0.0f) {
        st.eulaScroll -= in.wheel * 52.0f;
        if (st.eulaScroll > maxScroll) st.eulaScroll = maxScroll;
        if (st.eulaScroll < 0.0f) st.eulaScroll = 0.0f;
        ctx.shell.invalidate();
    }

    // 正文
    g.pushClip(box.shrink(1.0f));
    float ty = box.y + innerPad - st.eulaScroll;
    for (const auto& line : cached.lines) {
        if (ty + cached.lineH >= box.y && ty <= box.b()) {
            g.text(line, R(box.x + innerPad, ty, textW, cached.lineH), fBody,
                   theme::c(pal.textSub));
        }
        ty += cached.lineH;
    }
    g.popClip();

    // 滚动条（内容装得下就不画）
    if (maxScroll > 0.5f) {
        RectF track = R(box.r() - 9.0f, box.y + 6.0f, 4.0f, box.h - 12.0f);
        g.fillRound(track, theme::c(pal.scrollTrack), 2.0f);
        float ratio = viewH / cached.totalH;
        float thumbH = std::max(24.0f, track.h * ratio);
        float thumbY = track.y + (track.h - thumbH) * (st.eulaScroll / maxScroll);
        g.fillRound(R(track.x, thumbY, track.w, thumbH),
                    theme::c(pal.scrollThumb), 2.0f);
    }

    // ---- 底部：勾选确认 + 两个按钮
    bool readAll = st.eulaScroll >= maxScroll - 2.0f;

    float btnY = card.b() - kPadY - 34.0f;
    RectF agree = R(card.r() - kPadX - 132.0f, btnY, 132.0f, 34.0f);
    RectF quit  = R(agree.x - 8.0f - 92.0f, btnY, 92.0f, 34.0f);

    // 提示：没滚到底就说清楚为什么按钮是灰的
    auto* fHint = g.fmt(kFont, 11.5f, 400, 0, 0);
    if (!readAll) {
        g.text(L"↓ 请滚动阅读至末尾", R(x, btnY + 8.0f, quit.x - x - 8.0f, 20.0f),
               fHint, theme::c(pal.textMuted));
    } else {
        g.text(L"已读完", R(x, btnY + 8.0f, quit.x - x - 8.0f, 20.0f),
               fHint, theme::c(theme::ACCENT));
    }

    bool accepted = false;

    if (ctx.ui.button(quit, L"退出", false)) {
        logf("[eula] user declined, exiting");
        ctx.shell.quitApp();
        return false;
    }

    // 未读完时按钮置灰：button 的 enabled=false 会自己变灰并吞掉点击
    if (ctx.ui.button(agree, L"同意并继续", true, readAll)) {
        logf("[eula] accepted, version=%d", kEulaVersion);
        accepted = true;
    }

    // 键盘快捷：回车也能确认（读完的前提不变）
    if (readAll && in.keyEnter) {
        logf("[eula] accepted by Enter, version=%d", kEulaVersion);
        accepted = true;
    }

    return accepted;
}

} // namespace bd
