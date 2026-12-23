#include "window/WindowController.h"
#include "Version.h"
#include <shellapi.h>

namespace ui {
using namespace visual;
namespace {
// 关于作者页展示的作者信息：只需改这两行，无需动其它代码。
constexpr wchar_t kOriginalAuthor[] = L"https://github.com/Santonin205/Trae-Relay";
constexpr wchar_t kProjectAuthor[] = L"https://github.com/3529869821qqcom-lgtm/Trae-Relay2";

// 两个链接的点击区域（逻辑坐标），绘制时记录，供鼠标命中检测
R g_linkRect[2]{ {0,0,0,0}, {0,0,0,0} };
const wchar_t* const kLinks[2] = { kOriginalAuthor, kProjectAuthor };
}

// 供 WindowEvents 调用：命中检测（返回 0/1，-1 未命中）
int hitAboutLink(int x, int y) {
    for (int i = 0; i < 2; ++i) {
        const R& r = g_linkRect[i];
        if (r.w > 0 && x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h) return i;
    }
    return -1;
}

// 供 WindowEvents 调用：用默认浏览器打开链接
void openAboutLink(int index) {
    if (index < 0 || index > 1) return;
    ShellExecuteW(nullptr, L"open", kLinks[index], nullptr, nullptr, SW_SHOWNORMAL);
}

void WindowController::paintAboutPage(Canvas& dc, int width, int) {
    paintPageHeader(dc, width, L"关于作者");
    paintPanel(dc, 40, 76, width - 80, 580);
    // —— 应用 ——
    paintGroupLabel(dc, 60, 96, L"应用");
    drawText(dc, L"Trae Relay", { 60, 120, 320, 34 }, FTitle, C_TEXT,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    drawText(dc, L"本地 HTTP 反代 + 破甲提示词注入工具", { 60, 156, width - 120, 24 }, FSmall, C_MUTED,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    drawDivider(dc, 60, 196, width - 60);
    // —— 作者 ——
    paintGroupLabel(dc, 60, 212, L"作者");
    drawText(dc, L"原作者", { 60, 244, 120, 30 }, FBody, C_TEXT,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    drawText(dc, L"本项目作者", { 60, 286, 120, 30 }, FBody, C_TEXT,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    // 链接：浅绿圆角胶囊卡片 + 左侧信号圆点 + 完整 URL + 右侧"打开 ↗"，整块可点击
    const int linkY[2] = { 244, 286 };
    for (int i = 0; i < 2; ++i) {
        R pill{ 180, linkY[i] - 2, width - 240, 34 };
        dc.roundRect(pill, 6, C_ACCENT_SOFT, C_BORDER, 1.f);
        // 左侧强调圆点
        dc.ellipse({ pill.x + 12, pill.y + 13, 8, 8 }, C_ACCENT);
        // URL 文字
        drawText(dc, kLinks[i], { pill.x + 30, pill.y, pill.w - 118, pill.h }, FValue,
                 C_ACCENT_INK, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        // 右侧打开提示
        drawText(dc, L"打开 ↗", { pill.x + pill.w - 84, pill.y, 72, pill.h }, FSmall,
                 C_ACCENT, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
        g_linkRect[i] = pill;
    }
    drawText(dc, L"版本", { 60, 328, 120, 30 }, FBody, C_TEXT,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    drawText(dc, TRAERELAY_VERSION_W, { 180, 328, width - 240, 30 }, FValue, C_TEXT,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    drawDivider(dc, 60, 372, width - 60);
    // —— 说明（逐行绘制，避免 WORDBREAK 把编号拆乱）——
    paintGroupLabel(dc, 60, 388, L"说明");
    const wchar_t* lines[] = {
        L"基于原项目深度优化，v0.26 本次改进：",
        L"1. 反代接口重写：上游请求链路重构，兼容更稳定",
        L"2. 系统级注入：规则随进程生效，无需客户端常开",
        L"3. 破甲规则内置：精简版规则随 exe 部署，开箱即用",
        L"4. 保留 v0.25 破甲提示词与出站优化，长上下文稳定交付",
        L"5. 真实头像/用户名圆形加载与本地缓存复用，缓存零网络请求",
        L"6. 风控保护：单账号串行、请求限速、缓存复用降频，降低触发风控",
        L"7. UI 界面保持一致，仅上游协议与注入方式改变",
    };
    int y = 416;
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i) {
        drawText(dc, lines[i], { 60, y, width - 120, 22 }, FSmall,
                 i == 0 ? C_ACCENT_INK : C_TEXT, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        y += 24;
    }
}

} // namespace ui
