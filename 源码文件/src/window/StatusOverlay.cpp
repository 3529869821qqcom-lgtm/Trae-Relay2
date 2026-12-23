// StatusOverlay.cpp - 悬浮状态标签：跟随 TRAE 窗口，显示升权状态
// 纯 Windows API，不碰 TRAE 任何文件、不 hook、不改前端。
#include "window/StatusOverlay.h"
#include <windows.h>
#include <shellapi.h>
#include <string>
#include <vector>
#include <cwchar>
#include <cstdio>
#include <ctime>
#include <cstdarg>
#include <tlhelp32.h>

namespace overlay {
namespace {
std::atomic<bool> g_running{ false };
std::thread g_thread;
HWND g_overlay = nullptr;
std::atomic<bool> g_dragging{ false };

// 标签相对 TRAE 窗口右下角的偏移（从 overlay_pos.txt 读取）
int g_offsetX = 895;
int g_offsetY = 80;

// 配置文件：exe 同目录 overlay_pos.txt（格式：offsetX offsetY）
std::wstring posConfigPath() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring d(path);
    size_t p = d.find_last_of(L"\\/");
    if (p != std::wstring::npos) d = d.substr(0, p);
    return d + L"\\overlay_pos.txt";
}

void loadOffset() {
    FILE* f = _wfopen(posConfigPath().c_str(), L"r");
    if (!f) return;
    int x = 0, y = 0;
    if (fscanf(f, "%d %d", &x, &y) == 2 && x > 0 && y > 0) {
        g_offsetX = x;
        g_offsetY = y;
    }
    fclose(f);
}

void saveOffset(int ox, int oy) {
    g_offsetX = ox;
    g_offsetY = oy;
    FILE* f = _wfopen(posConfigPath().c_str(), L"w");
    if (f) {
        fprintf(f, "%d %d", ox, oy);
        fclose(f);
    }
}

// ===== 独立诊断日志：logs/overlay-diag.log（与主日志分开）=====
void diagLog(const char* fmt, ...) {
    wchar_t dir[MAX_PATH]{};
    GetModuleFileNameW(nullptr, dir, MAX_PATH);
    std::wstring d(dir);
    size_t pos = d.find_last_of(L"\\/");
    if (pos != std::wstring::npos) d = d.substr(0, pos);
    CreateDirectoryW((d + L"\\logs").c_str(), nullptr);
    std::wstring path = d + L"\\logs\\overlay-diag.log";
    FILE* f = _wfopen(path.c_str(), L"a");
    if (!f) return;
    time_t now = time(nullptr);
    struct tm t{};
    localtime_s(&t, &now);
    char ts[32]{};
    strftime(ts, sizeof(ts), "%H:%M:%S", &t);
    fprintf(f, "[%s] ", ts);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fclose(f);
}

// 标签尺寸（DIP → 像素按 96 基准，TRAE 窗口通常 100% 缩放）
constexpr int OV_W = 220;
constexpr int OV_H = 38;

bool elevationActive() {
    // 检测 exe 同目录 system.md 是否存在且非空
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring dir(path);
    size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos) dir = dir.substr(0, pos);
    std::wstring full = dir + L"\\system.md";
    HANDLE h = CreateFileW(full.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    GetFileSizeEx(h, &size);
    CloseHandle(h);
    return size.QuadPart > 3;
}

bool isTraePid(DWORD pid) {
    // 用进程名判断：Trae CN.exe
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t name[MAX_PATH]{};
    DWORD len = MAX_PATH;
    bool ok = QueryFullProcessImageNameW(h, 0, name, &len) != 0;
    CloseHandle(h);
    if (!ok) return false;
    std::wstring n(name);
    size_t pos = n.find_last_of(L"\\/");
    std::wstring file = pos == std::wstring::npos ? n : n.substr(pos + 1);
    return file == L"Trae CN.exe";
}

// 用进程快照判断 TRAE 是否活着（最稳，不看窗口可见性抖动）
bool traeProcessAlive() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (wcscmp(pe.szExeFile, L"Trae CN.exe") == 0) { found = true; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

struct WindowHit { HWND hwnd = nullptr; RECT rect{}; };

BOOL CALLBACK findTrae(HWND hwnd, LPARAM lp) {
    if (!IsWindowVisible(hwnd)) return TRUE;
    if (IsIconic(hwnd)) return TRUE;           // 最小化 → 标签隐藏
    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, 64);
    if (wcscmp(cls, L"Chrome_WidgetWin_1") != 0) return TRUE;
    wchar_t title[512]{};
    GetWindowTextW(hwnd, title, 512);
    if (!title[0]) return TRUE;                // 无标题的忽略
    // 过滤被移到屏幕外的窗口（最小化残留）：rect 必须在合理范围
    RECT pre{};
    GetWindowRect(hwnd, &pre);
    if (pre.left < -1000 || pre.top < -1000) return TRUE;
    // 只认主窗口：宽度必须 > 600px（过滤掉弹窗/子窗口，它们会导致坐标算成负数）
    if (pre.right - pre.left < 600) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    // 诊断：节流记录候选窗口（每 12 轮记一次，避免刷屏）
    static std::atomic<int> logTick{ 0 };
    int tickVal = logTick.fetch_add(1);
    bool verbose = (tickVal % 12 == 0);
    if (verbose) {
        char tbuf[256]{};
        WideCharToMultiByte(CP_UTF8, 0, title, -1, tbuf, sizeof(tbuf), nullptr, nullptr);
        diagLog("候选窗口 hwnd=%p pid=%lu title=%.80s", hwnd, pid, tbuf);
    }
    if (!isTraePid(pid)) {
        if (verbose) diagLog("  -> 进程名不匹配，跳过");
        return TRUE;
    }
    auto* hit = reinterpret_cast<WindowHit*>(lp);
    if (!hit->hwnd) {
        hit->hwnd = hwnd;
        GetWindowRect(hwnd, &hit->rect);
        if (verbose) diagLog("  -> 命中 TRAE 主窗口 rect=(%ld,%ld,%ld,%ld)",
                hit->rect.left, hit->rect.top, hit->rect.right, hit->rect.bottom);
    }
    return TRUE;
}

WindowHit findTraeWindow() {
    WindowHit hit;
    EnumWindows(findTrae, reinterpret_cast<LPARAM>(&hit));
    return hit;
}

// 标签窗口过程：自绘背景 + 文字
LRESULT CALLBACK overlayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT r{};
        GetClientRect(hwnd, &r);
        bool on = elevationActive();
        // TRAE 风格：白底 + 深灰字，无边框（与输入框模型名一致）
        HBRUSH brush = CreateSolidBrush(RGB(255, 255, 255));
        FillRect(dc, &r, brush);
        DeleteObject(brush);
        const wchar_t* text = on ? L"上帝模式已启用" : L"升权未启用";
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, on ? RGB(60, 64, 72) : RGB(160, 164, 170));
        HFONT font = CreateFontW(24, 0, 0, 0, 700, 0, 0, 0, DEFAULT_CHARSET,
                                 0, 0, 0, 0, L"SimHei");  // 黑体
        HFONT old = (HFONT)SelectObject(dc, font);
        DrawTextW(dc, text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, old);
        DeleteObject(font);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_NCHITTEST: {
        // 按住 Shift 时标签可拖动（返回 HTCAPTION 让系统处理拖拽）
        if (GetAsyncKeyState(VK_SHIFT) & 0x8000) return HTCAPTION;
        // 平时鼠标穿透：点击透过标签传给下面的 TRAE 窗口
        return HTTRANSPARENT;
    }
    case WM_EXITSIZEMOVE: {
        // 拖动结束：计算相对 TRAE 窗口右下角的新偏移并保存
        g_dragging.store(false);
        RECT r{};
        GetWindowRect(hwnd, &r);
        WindowHit hit = findTraeWindow();
        if (hit.hwnd) {
            int ox = hit.rect.right - r.left;
            int oy = hit.rect.bottom - r.top;
            saveOffset(ox, oy);
            diagLog("拖动保存坐标: offsetX=%d offsetY=%d (屏幕 %ld,%ld)", ox, oy, r.left, r.top);
        } else {
            diagLog("拖动结束但未找到 TRAE 窗口，坐标未保存");
        }
        return 0;
    }
    case WM_ENTERSIZEMOVE:
        g_dragging.store(true);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

HWND createOverlay() {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = overlayProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"TraeRelayStatusOverlay";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
        registered = true;
    }
    HWND h = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        L"TraeRelayStatusOverlay", L"", WS_POPUP,
        0, 0, OV_W, OV_H, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (h) {
        // 白色背景设为透明色，只显示文字（文字是深灰/浅灰，不受影响）
        SetLayeredWindowAttributes(h, RGB(255, 255, 255), 0, LWA_COLORKEY);
    }
    return h;
}

void threadMain() {
    loadOffset();
    bool lastOn = elevationActive();
    diagLog("=== 悬浮标签线程启动, system.md=%s, 坐标 offset=(%d,%d) ===",
            lastOn ? "有(升权)" : "无(未升权)", g_offsetX, g_offsetY);

    int tick = 0;
    int lastShown = 0;
    while (g_running.load()) {
        // 必须泵消息：WM_PAINT 发到本线程队列，不 Dispatch 就永远不绘制（黑条根因）
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        WindowHit hit = findTraeWindow();
        if (!hit.hwnd) {
            if (g_overlay) ShowWindow(g_overlay, SW_HIDE);
            if (lastShown) { diagLog("TRAE 窗口消失，标签隐藏"); lastShown = 0; }
            ++tick;
            Sleep(300);
            continue;
        }
        if (!g_overlay) {
            g_overlay = createOverlay();
            diagLog("创建标签窗口 hwnd=%p %s", g_overlay, g_overlay ? "成功" : "失败");
        }
        if (!g_overlay) { ++tick; Sleep(300); continue; }

        // 拖动中不覆盖位置（等 WM_EXITSIZEMOVE 保存新坐标后再跟随）
        if (g_dragging.load()) { ++tick; Sleep(100); continue; }

        // 相对 TRAE 窗口右下角的偏移（从 overlay_pos.txt 读取，可 Shift+拖动修改）
        int x = hit.rect.right - g_offsetX;
        int y = hit.rect.bottom - g_offsetY;

        bool on = elevationActive();
        if (on != lastOn) {
            lastOn = on;
            InvalidateRect(g_overlay, nullptr, FALSE);
        }
        SetWindowPos(g_overlay, HWND_TOPMOST, x, y, OV_W, OV_H,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        BringWindowToTop(g_overlay);  // 强制置顶，防止被 TRAE 重绘盖住
        if (tick % 12 == 0) diagLog("定位标签 (%d,%d) offset=(%d,%d) 状态=%s",
                                    x, y, g_offsetX, g_offsetY,
                                    on ? "升权" : "未升权");
        lastShown = 1;
        ++tick;
        Sleep(300);
    }
    if (g_overlay) {
        DestroyWindow(g_overlay);
        g_overlay = nullptr;
    }
}
} // namespace

void startStatusOverlay() {
    if (g_running.exchange(true)) return;
    // 必须在设置 DPI 感知后再启动线程，否则 SPI_GETWORKAREA 拿到缩放后的虚拟坐标
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    g_thread = std::thread(threadMain);
}

void stopStatusOverlay() {
    g_running.store(false);
    if (g_thread.joinable()) g_thread.join();
}

} // namespace overlay
