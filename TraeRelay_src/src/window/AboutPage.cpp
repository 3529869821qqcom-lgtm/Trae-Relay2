#include "window/WindowController.h"
#include "Version.h"

namespace ui {
using namespace visual;
namespace {
// 关于作者页展示的作者信息：只需改这两行，无需动其它代码。
constexpr wchar_t kOriginalAuthor[] = L"https://github.com/Santonin205/Trae-Relay";
constexpr wchar_t kProjectAuthor[] = L"https://github.com/3529869821qqcom-lgtm/Trae-Relay2";
constexpr wchar_t kDescription[] = L"把大佬的软件优化了一下然后加了破甲";
}

void WindowController::paintAboutPage(Canvas& dc, int width, int) {
    paintPageHeader(dc, width, L"关于作者");
    paintPanel(dc, 40, 76, width - 80, 476);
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
    drawText(dc, kOriginalAuthor, { 180, 244, width - 240, 30 }, FValue, C_ACCENT_INK,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    drawText(dc, L"本项目作者", { 60, 286, 120, 30 }, FBody, C_TEXT,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    drawText(dc, kProjectAuthor, { 180, 286, width - 240, 30 }, FValue, C_ACCENT_INK,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    drawText(dc, L"版本", { 60, 328, 120, 30 }, FBody, C_TEXT,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    drawText(dc, TRAERELAY_VERSION_W, { 180, 328, width - 240, 30 }, FValue, C_TEXT,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    drawDivider(dc, 60, 372, width - 60);
    // —— 说明 ——
    paintGroupLabel(dc, 60, 388, L"说明");
    drawText(dc, kDescription, { 60, 416, width - 120, 96 }, FBody, C_TEXT, DT_LEFT | DT_WORDBREAK);
}

} // namespace ui
