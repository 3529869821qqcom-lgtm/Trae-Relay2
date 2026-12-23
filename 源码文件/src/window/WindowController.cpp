#include "window/WindowController.h"
#include "app/Service.h"
#include "ui/Dpi.h"
#include <dwmapi.h>

namespace ui {
using namespace visual;

WindowController::WindowController()
    : brCanvas_(CreateSolidBrush(C_CANVAS)), brSurface_(CreateSolidBrush(C_SURFACE)) {
}

WindowController::~WindowController() {
    credentials::stopLogin();
    if(credentialWorker_.joinable())credentialWorker_.join();
    startupWorker_.request_stop();
    creditsWorker_.request_stop();
    checkinWorker_.request_stop();
    profileWorker_.request_stop();
    if (startupWorker_.joinable()) startupWorker_.join();
    if (creditsWorker_.joinable()) creditsWorker_.join();
    if (checkinWorker_.joinable()) checkinWorker_.join();
    if (profileWorker_.joinable()) profileWorker_.join();
    if (IsWindow(copyToast_)) DestroyWindow(copyToast_);
    if (IsWindow(hwnd_)) DestroyWindow(hwnd_);
    trayRemove();
    service::stop();
    deleteFonts();
    UnregisterClassW(L"TraeRelayCopyToast", GetModuleHandleW(nullptr));
    UnregisterClassW(L"TraeRelayPage", GetModuleHandleW(nullptr));
    UnregisterClassW(L"TraeRelayMain", GetModuleHandleW(nullptr));
    DeleteObject(brCanvas_);
    DeleteObject(brSurface_);
    releaseDrawing();
}

LRESULT CALLBACK WindowController::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<WindowController*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        self = static_cast<WindowController*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
    auto result = self->handleMessage(hwnd, msg, wp, lp);
    if (msg == WM_NCDESTROY) {
        releaseSurface(hwnd);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        self->hwnd_ = nullptr;
    }
    return result;
}

LRESULT CALLBACK WindowController::pageProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<WindowController*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        self = static_cast<WindowController*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    LRESULT result = self ? self->handlePageMessage(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    if (msg == WM_NCDESTROY) releaseSurface(hwnd);
    return result;
}


HWND WindowController::pageHwnd(int page) {
    switch (page) {
    case PAGE_STATUS: return pageStatus_;
    case PAGE_SETTINGS: return pageSettings_;
    case PAGE_CREDENTIALS: return pageCredentials_;
    case PAGE_ABOUT: return pageAbout_;
    case PAGE_DONATE: return pageDonate_;
    case PAGE_CHAT: return pageChat_;
    default: return pageUsage_;
    }
}

bool WindowController::isChecked(int id) {
    auto it = checkStates_.find(id);
    return it != checkStates_.end() && it->second;
}

void WindowController::setChecked(int id, bool value) { checkStates_[id] = value; }

void WindowController::toggleChecked(int id) { checkStates_[id] = !isChecked(id); }

void WindowController::rebuildFonts(HWND hwnd) {
    createFonts(dpi::forWindow(hwnd));
    applyControlFonts(hwnd);
}

void WindowController::configureTitleBar(HWND hwnd) {
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
    COLORREF caption = C_INK;
    COLORREF text = C_SURFACE;
    DwmSetWindowAttribute(hwnd, 35, &caption, sizeof(caption));
    DwmSetWindowAttribute(hwnd, 36, &text, sizeof(text));
}

void WindowController::registerClasses() {
    HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW pageClass{};
    pageClass.cbSize = sizeof(pageClass);
    pageClass.lpfnWndProc = pageProc;
    pageClass.hInstance = instance;
    pageClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    pageClass.hbrBackground = brCanvas_;
    pageClass.style = CS_DBLCLKS; // 让对话页收到 WM_LBUTTONDBLCLK（双击气泡弹出可选中文本框）
    pageClass.lpszClassName = L"TraeRelayPage";
    RegisterClassExW(&pageClass);
    WNDCLASSEXW mainClass{};
    mainClass.cbSize = sizeof(mainClass);
    mainClass.lpfnWndProc = wndProc;
    mainClass.hInstance = instance;
    mainClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    mainClass.hbrBackground = brCanvas_;
    mainClass.lpszClassName = L"TraeRelayMain";
    mainClass.hIcon = appIcon();
    mainClass.hIconSm = appIcon();
    RegisterClassExW(&mainClass);
    // 复制成功提示浮层：独立 TOPMOST 穿透窗口，永不被主窗 EDIT/BUTTON 子控件遮挡
    WNDCLASSEXW toastClass{};
    toastClass.cbSize = sizeof(toastClass);
    toastClass.lpfnWndProc = copyToastProc;
    toastClass.hInstance = instance;
    toastClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    toastClass.hbrBackground = nullptr;
    toastClass.lpszClassName = L"TraeRelayCopyToast";
    RegisterClassExW(&toastClass);
}

// 复制成功提示浮层：圆角浅绿胶囊 + 左侧绿色圆点 + 文案（GDI 自绘，窗口区由 SetWindowRgn 裁圆角）
LRESULT CALLBACK WindowController::copyToastProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<WindowController*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        self = static_cast<WindowController*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (msg == WM_TIMER) {
        KillTimer(hwnd, wp);
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    }
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const UINT dpi = dpi::forWindow(hwnd);
        // 浅绿底（窗口区已裁成圆角，四角天然透明）
        HBRUSH bg = CreateSolidBrush(C_ACCENT_SOFT);
        FillRect(dc, &rc, bg);
        DeleteObject(bg);
        // 绿色细边框
        HPEN pen = CreatePen(PS_SOLID, 1, C_ACCENT);
        HGDIOBJ oldPen = SelectObject(dc, pen);
        HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
        RoundRect(dc, 0, 0, rc.right, rc.bottom, MulDiv(16, dpi, 96), MulDiv(16, dpi, 96));
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
        DeleteObject(pen);
        // 左侧绿色圆点
        const int dot = MulDiv(10, dpi, 96);
        const int dotX = MulDiv(11, dpi, 96);
        const int dotY = (rc.bottom - dot) / 2;
        HBRUSH dotBrush = CreateSolidBrush(C_ACCENT);
        HGDIOBJ oldB = SelectObject(dc, dotBrush);
        Ellipse(dc, dotX, dotY, dotX + dot, dotY + dot);
        SelectObject(dc, oldB);
        DeleteObject(dotBrush);
        // 文案
        if (self) {
            HFONT font = ctrlFont(FBody);
            HGDIOBJ oldFont = font ? SelectObject(dc, font) : nullptr;
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, C_ACCENT_INK);
            RECT txt{ MulDiv(27, dpi, 96), 0, rc.right - MulDiv(8, dpi, 96), rc.bottom };
            DrawTextW(dc, self->copyToastText_.c_str(), -1, &txt, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
            if (oldFont) SelectObject(dc, oldFont);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void WindowController::showCopyToast(const RECT& anchorScreen, const std::wstring& text) {
    if (!hwnd_) return;
    copyToastText_ = text;
    const UINT dpi = dpi::forWindow(hwnd_);
    // 用 GDI 精确测量文字宽度，避免估算偏小导致文案被裁切
    int textPx = 0;
    HDC measure = GetDC(hwnd_);
    if (measure) {
        HFONT font = ctrlFont(FBody);
        HGDIOBJ old = font ? SelectObject(measure, font) : nullptr;
        SIZE sz{};
        GetTextExtentPoint32W(measure, text.c_str(), static_cast<int>(text.size()), &sz);
        textPx = sz.cx;
        if (old) SelectObject(measure, old);
        ReleaseDC(hwnd_, measure);
    }
    const int logicalW = 27 + MulDiv(textPx, 96, dpi) + 16;
    const int logicalH = 34;
    const int physW = MulDiv(logicalW, dpi, 96);
    const int physH = MulDiv(logicalH, dpi, 96);
    if (!IsWindow(copyToast_)) {
        copyToast_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            L"TraeRelayCopyToast", nullptr, WS_POPUP,
            0, 0, physW, physH, hwnd_, nullptr, GetModuleHandleW(nullptr), this);
    }
    if (!copyToast_) return;
    // 圆角窗口区域（半径 8 逻辑像素），系统接管 HRGN 所有权
    HRGN rgn = CreateRoundRectRgn(0, 0, physW + 1, physH + 1,
                                  MulDiv(16, dpi, 96), MulDiv(16, dpi, 96));
    SetWindowRgn(copyToast_, rgn, TRUE);
    SetWindowPos(copyToast_, HWND_TOPMOST, 0, 0, physW, physH, SWP_NOACTIVATE | SWP_NOMOVE);
    // 就近定位：优先显示在锚点按钮正上方居中；越界则改到下方
    int x = anchorScreen.left + ((anchorScreen.right - anchorScreen.left) - physW) / 2;
    int y = anchorScreen.top - physH - 6;
    RECT owner{};
    GetWindowRect(hwnd_, &owner);
    if (y < owner.top + 4) y = anchorScreen.bottom + 6;
    if (x < owner.left + 4) x = owner.left + 4;
    if (x + physW > owner.right - 4) x = owner.right - 4 - physW;
    SetWindowPos(copyToast_, HWND_TOPMOST, x, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
    InvalidateRect(copyToast_, nullptr, FALSE);
    ShowWindow(copyToast_, SW_SHOWNOACTIVATE);
    // 1.5s 自动消失；重复点击会重置定时器并重新显示，从而重复出现
    SetTimer(copyToast_, 1, 1500, nullptr);
}

void WindowController::hideCopyToast() {
    if (IsWindow(copyToast_)) {
        KillTimer(copyToast_, 1);
        ShowWindow(copyToast_, SW_HIDE);
    }
}

int WindowController::runGui(bool startMinimized) {
    startMinimized_ = startMinimized;
    INITCOMMONCONTROLSEX controls{ sizeof(controls), ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&controls);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HINSTANCE instance = GetModuleHandleW(nullptr);
    registerClasses();
    // 初始窗口尺寸按主显示器有效 DPI（窗口未创建时 GetDpiForWindow 不可用、
    // GetDpiForSystem 在部分机器返回 96 与实际缩放不符）。
    UINT initialDpi = dpi::forPrimaryMonitor();
    int width = MulDiv(1180, initialDpi, 96);
    int height = MulDiv(760, initialDpi, 96);
    // 创建时直接定位到主屏工作区正中央，避免窗口先出现在默认位置再移动
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int winX = work.left + ((work.right - work.left) - width) / 2;
    int winY = work.top + ((work.bottom - work.top) - height) / 2;
    if (winX < work.left) winX = work.left;
    if (winY < work.top) winY = work.top;
    HWND hwnd = CreateWindowExW(0, L"TraeRelayMain", L"Trae Relay",
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, winX, winY, width, height,
                                nullptr, nullptr, instance, this);
    trayAdd(hwnd);
    if (startMinimized) {
        ShowWindow(hwnd, SW_HIDE);
    } else {
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
    }
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return static_cast<int>(msg.wParam);
}

} // namespace ui
