#include "window/WindowController.h"
#include "ui/UiStyle.h"

namespace ui {
using namespace visual;

namespace {
// 与 app.rc 中 RCDATA 资源 ID 一致（内嵌 PNG）
constexpr int kDonateResId = 201;
constexpr int kQQResId = 207;
constexpr double kDonateAspect = 1344.0 / 1792.0; // 捐赠图宽高比
constexpr double kQQAspect = 375.0 / 554.0;       // QQ 交流图宽高比
constexpr wchar_t kQQNumber[] = L"1140184774";
// QQ 号复制按钮的命中区域（逻辑坐标），绘制时记录
R g_qqCopyRect{ 0, 0, 0, 0 };
}

// 供 WindowEvents 调用：命中 QQ 号复制按钮
bool hitDonateCopy(int x, int y) {
    const R& r = g_qqCopyRect;
    return r.w > 0 && x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h;
}

// 供 WindowEvents 调用：QQ 号复制按钮的屏幕矩形（供浮层 toast 就近定位）
RECT donateCopyAnchor(HWND page) {
    const R& r = g_qqCopyRect;
    RECT phys = physRect(page, r.x, r.y, r.w, r.h);
    POINT pt{ phys.left, phys.top };
    ClientToScreen(page, &pt);
    return { pt.x, pt.y, pt.x + (phys.right - phys.left), pt.y + (phys.bottom - phys.top) };
}

void WindowController::paintDonatePage(Canvas& dc, int width, int height) {
    paintPageHeader(dc, width, L"捐赠");

    // 内容区左右分栏：左侧 QQ 交流（文字 + 图片），右侧捐赠二维码
    const int areaX = 40, areaY = 12;
    const int areaW = width - 80;
    const int areaH = height - 12 - 4;
    const int gap = 20;
    const int colW = (areaW - gap) / 2;
    if (colW <= 0 || areaH <= 0) return;

    // —— 左栏：问题交流 QQ ——
    const int leftX = areaX;
    drawText(dc, L"问题交流移步QQ", { leftX, areaY + 4, colW, 26 }, FLabel, C_ACCENT_INK,
             DT_CENTER | DT_SINGLELINE | DT_VCENTER);
    // QQ 号 + 复制按钮，整组水平居中
    const float numW = dc.textWidth(kQQNumber, FTitle);
    constexpr int btnSize = 28, btnGap = 8;
    const int groupW = static_cast<int>(numW) + btnGap + btnSize;
    const int groupX = leftX + (colW - groupW) / 2;
    const int numY = areaY + 32;
    drawText(dc, kQQNumber, { groupX, numY, static_cast<int>(numW) + 2, 34 }, FTitle, C_TEXT,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    R copyBtn{ groupX + static_cast<int>(numW) + btnGap, numY + 3, btnSize, btnSize };
    dc.roundRect(copyBtn, 4, C_ACCENT_SOFT, C_BORDER);
    dc.icon(ButtonIcon::Copy, { copyBtn.x + 6, copyBtn.y + 6, btnSize - 12, btnSize - 12 }, C_ACCENT_INK);
    g_qqCopyRect = copyBtn;

    const int qqTop = areaY + 74;
    const int qqAvailH = areaH - 74;
    int qw = colW, qh = static_cast<int>(qw / kQQAspect);
    if (qh > qqAvailH) { qh = qqAvailH; qw = static_cast<int>(qh * kQQAspect); }
    const int qx = leftX + (colW - qw) / 2;
    const int qy = qqTop + (qqAvailH - qh) / 2;
    dc.drawImageFromResource(kQQResId, { qx, qy, qw, qh });

    // —— 右栏：捐赠二维码（等比 contain 居中）——
    const int rightX = areaX + colW + gap;
    int dw = colW, dh = static_cast<int>(dw / kDonateAspect);
    if (dh > areaH) { dh = areaH; dw = static_cast<int>(dh * kDonateAspect); }
    const int dx = rightX + (colW - dw) / 2;
    const int dy = areaY + (areaH - dh) / 2;
    dc.drawImageFromResource(kDonateResId, { dx, dy, dw, dh });
}

} // namespace ui
