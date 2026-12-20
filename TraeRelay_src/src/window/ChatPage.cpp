// ChatPage.cpp - 对话页：TRAE 风格气泡消息 + 流式回复 + 历史落盘
#include "window/WindowController.h"
#include "ui/UiDrawing.h"
#include "ui/UiLayout.h"
#include "ui/Dpi.h"
#include "common/Http.h"
#include "common/Json.h"
#include "common/Log.h"
#include "common/Settings.h"
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shlobj.h>
#include <fstream>
#include <filesystem>
#include <ctime>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <sstream>
#include <cctype>

namespace ui {

using namespace visual;

static std::string chatDir() { return exeDir() + "\\chats"; }

static std::string chatHistoryPath() {
    time_t now = time(nullptr);
    tm lt{};
    localtime_s(&lt, &now);
    char name[64];
    snprintf(name, sizeof(name), "\\chat-%04d%02d%02d.jsonl",
             lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    return chatDir() + name;
}

// 行高（DIP）：FBody 10pt ≈ 18，FSmall 9pt ≈ 15
static float fontLineHeight(FontId f) { return f == FSmall ? 16.f : 20.f; }

// 当前时间 "HH:MM"，用于 assistant 气泡下方显示
static std::string nowTimeString() {
    time_t t = time(nullptr);
    tm lt{};
    localtime_s(&lt, &t);
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d", lt.tm_hour, lt.tm_min);
    return buf;
}

// 把模型回复里连续的空行压成单个换行，避免气泡中间出现一大块空白（"消失一块"观感）。
static std::wstring normalizeChatText(const std::string& utf8) {
    std::wstring s = toWide(utf8);
    std::wstring out;
    out.reserve(s.size());
    bool lastNl = false;
    for (wchar_t ch : s) {
        if (ch == L'\r') continue;
        if (ch == L'\n') {
            if (lastNl) continue; // 跳过连续换行
            lastNl = true;
        } else lastNl = false;
        out.push_back(ch);
    }
    return out;
}

// 单字符宽度缓存：textWidth 每次都建 DirectWrite layout，逐字符调用会卡死。
// 字体固定，缓存 "字体+字符" 的宽度即可（ASCII/中文字符种类有限）。
static float charWidth(Canvas& dc, wchar_t ch, FontId font) {
    struct Key { FontId font; wchar_t ch; bool operator<(const Key& o) const {
        return font != o.font ? font < o.font : ch < o.ch; } };
    static std::map<Key, float> cache;
    Key k{ font, ch };
    auto it = cache.find(k);
    if (it != cache.end()) return it->second;
    float w = dc.textWidth(std::wstring_view(&ch, 1), font);
    cache[k] = w;
    return w;
}

// 估算文本在 maxWidth 内按字符断行的行数（中文为主，逐字符累加宽度）。
static int wrappedLineCount(Canvas& dc, const std::wstring& text, FontId font, float maxWidth) {
    if (text.empty()) return 1;
    int lines = 1;
    float cur = 0.f;
    for (wchar_t ch : text) {
        if (ch == L'\n') { ++lines; cur = 0.f; continue; }
        float w = charWidth(dc, ch, font);
        if (cur + w > maxWidth && cur > 0.f) { ++lines; cur = w; }
        else cur += w;
    }
    return lines;
}

// ===== 轻量 Markdown 渲染：标题 / 加粗 / 行内代码 =====
enum class MdStyle { Normal, Bold, Code, Heading };
static FontId mdFont(MdStyle s) {
    switch (s) {
    case MdStyle::Heading:
    case MdStyle::Bold: return FLabel;   // semibold
    case MdStyle::Code: return FSmall;
    default: return FBody;
    }
}
static COLORREF mdColor(MdStyle s) {
    switch (s) {
    case MdStyle::Heading: return C_ACCENT_INK;
    case MdStyle::Code: return C_CORAL;
    default: return C_TEXT;
    }
}
struct MdChar { wchar_t ch; MdStyle style; };
struct MdLine { std::vector<MdChar> chars; };

static std::vector<MdLine> parseMarkdown(const std::wstring& text) {
    std::vector<std::wstring> raw;
    size_t start = 0;
    for (size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == L'\n') {
            raw.push_back(text.substr(start, i - start));
            start = i + 1;
        }
    }
    if (raw.size() > 1 && raw.back().empty()) raw.pop_back();
    std::vector<MdLine> lines;
    lines.reserve(raw.size());
    for (const auto& ln : raw) {
        MdLine out;
        size_t i = 0;
        int hashes = 0;
        while (i < ln.size() && ln[i] == L'#') { ++hashes; ++i; }
        MdStyle base = MdStyle::Normal;
        if (hashes >= 1 && hashes <= 6 && i < ln.size() && ln[i] == L' ') {
            base = MdStyle::Heading;
            ++i;
        } else i = 0;
        while (i < ln.size()) {
            wchar_t ch = ln[i];
            if (ch == L'*' && i + 1 < ln.size() && ln[i + 1] == L'*') {
                size_t end = ln.find(L"**", i + 2);
                if (end != std::wstring::npos) {
                    for (size_t k = i + 2; k < end; ++k) out.chars.push_back({ ln[k], MdStyle::Bold });
                    i = end + 2; continue;
                }
            }
            if (ch == L'`') {
                size_t end = ln.find(L'`', i + 1);
                if (end != std::wstring::npos) {
                    for (size_t k = i + 1; k < end; ++k) out.chars.push_back({ ln[k], MdStyle::Code });
                    i = end + 1; continue;
                }
            }
            out.chars.push_back({ ch, base });
            ++i;
        }
        lines.push_back(std::move(out));
    }
    return lines;
}

struct MdSeg { std::wstring text; FontId font; COLORREF color; };
struct MdPhysLine { std::vector<MdSeg> segs; float height = 20.f; };
static float mdLineHeight(MdLine& line) {
    return (!line.chars.empty() && line.chars[0].style == MdStyle::Heading) ? 24.f : 20.f;
}
// 把一行按可用宽度拆成物理行（含样式分段），测量与绘制共用。
static std::vector<MdPhysLine> layoutMdLine(Canvas& dc, const MdLine& line, float maxW, float height) {
    std::vector<MdPhysLine> out;
    MdPhysLine cur;
    cur.height = height;
    float x = 0.f;
    std::wstring segText;
    MdStyle segStyle = MdStyle::Normal;
    bool haveSeg = false;
    auto flush = [&]() { if (!segText.empty()) { cur.segs.push_back({ segText, mdFont(segStyle), mdColor(segStyle) }); segText.clear(); } };
    auto newline = [&]() { flush(); out.push_back(cur); cur.segs.clear(); x = 0.f; haveSeg = false; };
    if (line.chars.empty()) { newline(); return out; }
    for (const auto& sc : line.chars) {
        float w = charWidth(dc, sc.ch, mdFont(sc.style));
        if (x + w > maxW && x > 0.f) newline();
        if (!haveSeg || sc.style != segStyle) { flush(); segStyle = sc.style; haveSeg = true; }
        segText.push_back(sc.ch);
        x += w;
    }
    flush();
    out.push_back(cur);
    return out;
}
// 测量一条消息的 markdown 渲染总高度
static float mdTextHeight(Canvas& dc, const std::wstring& text, float maxW) {
    auto lines = parseMarkdown(text);
    float total = 0.f;
    for (auto& ln : lines) {
        auto phys = layoutMdLine(dc, ln, maxW, mdLineHeight(ln));
        total += (float)phys.size() * mdLineHeight(ln);
    }
    return total;
}
// 绘制一条消息的 markdown 富文本
static void paintMarkdown(Canvas& dc, const std::wstring& text, R box) {
    auto lines = parseMarkdown(text);
    int cy = box.y;
    for (auto& ln : lines) {
        auto phys = layoutMdLine(dc, ln, (float)box.w, mdLineHeight(ln));
        for (const auto& pl : phys) {
            int cx = box.x;
            for (const auto& seg : pl.segs) {
                float w = seg.text.empty() ? 0.f : dc.textWidth(seg.text, seg.font);
                if (!seg.text.empty())
                    dc.text(seg.text, R{ cx, cy, (int)w + 2, (int)pl.height }, seg.font, seg.color,
                            { TextAlign::Left, TextVertical::Top, false, false });
                cx += (int)w;
            }
            cy += (int)pl.height;
        }
    }
}

static constexpr int kChatScrollW = 14; // 消息区右侧给滚动条留的空间
static R chatMessageRect(int width, int height) {
    const int pad = 24, bottomH = 132, gap = 12;
    int top = 16;
    int bottom = height - bottomH - pad - gap;
    // 右侧留出滚动条宽度，避免气泡与复制按钮贴边被裁
    return R{ pad, top, width - 2 * pad - kChatScrollW, std::max(40, bottom - top) };
}

// 每条气泡的布局（逻辑像素），由 paint / EDIT 同步 / 复制按钮命中共用
struct BubbleLayout {
    int x, y, w, h;      // 气泡外框（相对页面，已减滚动）
    int tx, ty, tw, th;  // 文字区
    bool user;
};
// 复制按钮放气泡「下方」靠对齐侧（TRAE 风格），不遮挡文字。
// 宽度固定 52，兼容"复制"与"已复制"两种文字，避免加宽后右缘溢出被裁。
static R copyButtonRect(const BubbleLayout& L) {
    const int cbW = 52, cbH = 20;
    int cbX = L.user ? (L.x + L.w - cbW) : L.x;
    return R{ cbX, L.y + L.h + 4, cbW, cbH };
}
// "网页复制"按钮：放在 meta（模型·时间）之后
static R webCopyButtonRect(const BubbleLayout& L) {
    R cb = copyButtonRect(L);
    const int wbW = 72, gap = 8;
    int wx = cb.x + cb.w + gap;
    if (!L.user) wx += 320 + gap; // assistant 的 meta 占位
    return R{ wx, cb.y, wbW, cb.h };
}
static constexpr int kChatGapY = 30; // 给气泡下方复制按钮留出空间
// 计算相对布局（scroll=0，y 从 area.y 累加），仅供缓存未命中时调用。
static std::vector<BubbleLayout> computeChatLayoutsRaw(
    Canvas& dc, const std::vector<WindowController::ChatBubble>& view,
    const R& area, int* outTotalH) {
    std::vector<BubbleLayout> out;
    const float maxBubbleW = area.w * 0.78f;
    const int textPadX = 14, textPadY = 12, avatarW = 26, gapY = kChatGapY;
    int y = area.y;
    int total = 0;
    for (const auto& m : view) {
        std::wstring wt = normalizeChatText(m.content);
        if (wt.empty()) wt = L"…";
        bool user = m.role != "assistant";
        float fullW = dc.textWidth(wt, FBody) + 2.f * textPadX + (user ? 0.f : avatarW);
        int bw = (int)std::min(maxBubbleW, std::max(140.f, fullW + 16.f));
        int availW = bw - 2 * textPadX - (user ? 0 : avatarW);
        int bh = (int)std::ceil(mdTextHeight(dc, wt, (float)availW)) + 2 * textPadY;
        int bx = user ? (area.x + area.w - bw) : area.x;
        out.push_back({ bx, y, bw, bh,
                        bx + textPadX + (user ? 0 : avatarW), y + textPadY,
                        bw - 2 * textPadX - (user ? 0 : avatarW), bh - 2 * textPadY, user });
        y += bh + gapY;
        total += bh + gapY;
    }
    if (outTotalH) *outTotalH = total;
    return out;
}

// 带缓存的布局：内容/宽度不变时直接复用，滚动只做 y 平移，避免每次全量测量导致卡顿。
static std::vector<BubbleLayout> computeChatLayouts(
    Canvas& dc, const std::vector<WindowController::ChatBubble>& view,
    const R& area, int scroll, int* outTotalH) {
    static std::string sig;
    static int sigW = -1, sigX = -1, sigY = -1;
    static std::vector<BubbleLayout> cache;
    static int cacheTotal = 0;
    // 签名：消息条数 + 各条内容(role+文本+model+time)拼接
    std::string now;
    now.reserve(64 + view.size() * 16);
    for (const auto& m : view) {
        now += m.role; now += ':'; now += m.content;
        now += '|'; now += m.model; now += m.time; now += '\n';
    }
    bool changed = (now != sig) || area.w != sigW || area.x != sigX || area.y != sigY || cache.size() != view.size();
    if (changed) {
        cache = computeChatLayoutsRaw(dc, view, area, &cacheTotal);
        sig = std::move(now); sigW = area.w; sigX = area.x; sigY = area.y;
    }
    if (outTotalH) *outTotalH = cacheTotal;
    if (scroll == 0) return cache;
    std::vector<BubbleLayout> out = cache;
    for (auto& L : out) { L.y -= scroll; L.ty -= scroll; }
    return out;
}

// ===== 模态文本框弹窗：Markdown 渲染 + 选中/双击/Ctrl+C 复制 =====
namespace {
// 每个可见字符的位置（用于命中与高亮），textIndex 指向 displayText（去掉 markdown 标记的纯文本）
struct DlgChar {
    wchar_t ch; int x, y, w, h; int index; FontId font; COLORREF color;
};
struct DlgLayout {
    std::vector<DlgChar> chars;
    std::wstring displayText; // 去掉 markdown 标记后的可复制文本
    int contentH = 0;
};
// 用 GDI 测字符宽（与 TextOutW 绘制同一套字体度量），避免 D2D/GDI 宽度不一致导致重叠
static int gdiCharWidth(HDC hdc, wchar_t ch, FontId font) {
    HFONT old = (HFONT)SelectObject(hdc, ctrlFont(font));
    SIZE sz{};
    GetTextExtentPoint32W(hdc, &ch, 1, &sz);
    SelectObject(hdc, old);
    return sz.cx;
}
static DlgLayout layoutDialogText(HDC hdc, const std::wstring& text, float maxW, int originX, int originY) {
    DlgLayout out;
    auto lines = parseMarkdown(text);
    int cy = originY;
    for (size_t li = 0; li < lines.size(); ++li) {
        auto& ln = lines[li];
        int lh = (int)mdLineHeight(ln);
        int cx = originX;
        for (const auto& sc : ln.chars) {
            int w = gdiCharWidth(hdc, sc.ch, mdFont(sc.style));
            if (cx + w > originX + maxW && cx > originX) { cx = originX; cy += lh; } // 自动换行
            DlgChar d{ sc.ch, cx, cy, w, lh, (int)out.displayText.size(), mdFont(sc.style), mdColor(sc.style) };
            out.displayText.push_back(sc.ch);
            out.chars.push_back(d);
            cx += w;
        }
        cy += lh;
        if (li + 1 < lines.size()) { // 逻辑换行也占位，复制时保留
            DlgChar d{ L'\n', originX, cy, 0, lh, (int)out.displayText.size(), FBody, C_TEXT };
            out.displayText.push_back(L'\n');
            out.chars.push_back(d);
            cy += lh;
        }
    }
    out.contentH = cy - originY;
    return out;
}

struct TextDlgState {
    std::wstring raw;
    DlgLayout layout;
    int selA = -1, selB = -1; // 选中区间（displayText 索引）
    bool dragging = false;
    int scrollY = 0;
    DlgLayout* lay() { return &layout; }
};

static constexpr int DLG_PAD = 12, DLG_BTN_Y = 364, DLG_VIEW_H = 340, DLG_W = 600, DLG_H = 440;
static void dlgCopy(HWND h, TextDlgState* st, bool all) {
    std::wstring text;
    if (all || st->selA < 0 || st->selB < 0 || st->selA == st->selB) text = st->layout.displayText;
    else {
        int a = std::min(st->selA, st->selB), b = std::max(st->selA, st->selB);
        text = st->layout.displayText.substr(a, b - a);
    }
    if (OpenClipboard(h)) {
        EmptyClipboard();
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
        if (mem) {
            wchar_t* p = (wchar_t*)GlobalLock(mem);
            memcpy(p, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(mem);
            SetClipboardData(CF_UNICODETEXT, mem);
        }
        CloseClipboard();
    }
    SetWindowTextW(GetDlgItem(h, 2), L"✓ 已复制");
}

// 命中：返回最近的字符索引（客户区坐标，已含 scrollY）
static int dlgHit(TextDlgState* st, int x, int y) {
    int best = -1; long long bestD = (1LL << 60);
    y += st->scrollY;
    for (const auto& c : st->layout.chars) {
        if (c.ch == L'\n') continue;
        int cx = c.x + c.w / 2, cy = c.y + c.h / 2;
        long long dx = cx - x, dy = cy - y;
        long long d = dx * dx + dy * dy;
        if (d < bestD) { bestD = d; best = c.index; }
    }
    return best;
}

LRESULT CALLBACK chatTextDlgProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    TextDlgState* st = (TextDlgState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        st = (TextDlgState*)cs->lpCreateParams;
        HFONT font = ctrlFont(FBody);
        CreateWindowExW(0, L"BUTTON", L"复制全文", WS_CHILD | WS_VISIBLE,
            DLG_PAD, DLG_BTN_Y, 100, 30, h, (HMENU)2, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(GetDlgItem(h, 2), WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        CreateWindowExW(0, L"BUTTON", L"关闭", WS_CHILD | WS_VISIBLE,
            DLG_W - 132, DLG_BTN_Y, 100, 30, h, (HMENU)3, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(GetDlgItem(h, 3), WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        // 预布局（用 GDI 测量，与绘制字体一致）
        if (HDC dc = GetDC(h)) {
            st->layout = layoutDialogText(dc, st->raw, (float)(DLG_W - 2 * DLG_PAD - 16), DLG_PAD, DLG_PAD);
            ReleaseDC(h, dc);
        }
        return 0;
    }
    case WM_PAINT: {
        if (!st) return 0;
        PAINTSTRUCT ps; HDC hdc = BeginPaint(h, &ps);
        RECT rc{}; GetClientRect(h, &rc);
        int cw = rc.right - rc.left, chh = rc.bottom - rc.top;
        // 内存 DC 双缓冲：先画到离屏位图，再一次性 BitBlt，消除选中/滚动闪烁
        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, chh);
        HGDIOBJ oldBmp = SelectObject(mem, bmp);
        FillRect(mem, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
        SetBkMode(mem, TRANSPARENT);
        int a = st->selA >= 0 ? std::min(st->selA, st->selB) : -1;
        int b = std::max(st->selA, st->selB);
        HFONT curFont = nullptr;
        HBRUSH hlBrush = CreateSolidBrush(RGB(199, 224, 255));
        for (const auto& c : st->layout.chars) {
            if (c.ch == L'\n') continue;
            int y = c.y - st->scrollY;
            if (y + c.h < DLG_PAD || y > DLG_VIEW_H) continue;
            if (a >= 0 && c.index >= a && c.index < b) {
                RECT hr{ c.x, y, c.x + c.w, y + c.h };
                FillRect(mem, &hr, hlBrush);
            }
            HFONT f = ctrlFont(c.font);
            if (f != curFont) { SelectObject(mem, f); curFont = f; }
            SetTextColor(mem, c.color);
            TextOutW(mem, c.x, y, &c.ch, 1);
        }
        DeleteObject(hlBrush);
        // 滚动条
        int viewH = DLG_VIEW_H - DLG_PAD;
        if (st->layout.contentH > viewH) {
            int trackX = DLG_W - 8;
            RECT tr{ trackX, DLG_PAD, trackX + 6, DLG_PAD + viewH };
            HBRUSH tb = CreateSolidBrush(RGB(238, 240, 239));
            FillRect(mem, &tr, tb); DeleteObject(tb);
            int thumbH = std::max(30, viewH * viewH / std::max(1, st->layout.contentH));
            int maxScroll = std::max(1, st->layout.contentH - viewH);
            int thumbY = DLG_PAD + (viewH - thumbH) * st->scrollY / maxScroll;
            RECT hr{ trackX, thumbY, trackX + 6, thumbY + thumbH };
            HBRUSH hb = CreateSolidBrush(RGB(185, 193, 189));
            FillRect(mem, &hr, hb); DeleteObject(hb);
        }
        BitBlt(hdc, 0, 0, cw, chh, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldBmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1; // 阻止系统擦背景造成闪烁（WM_PAINT 里已填充白底）
    case WM_VSCROLL: {
        int maxS = std::max(0, st->layout.contentH - DLG_VIEW_H);
        switch (LOWORD(wp)) {
        case SB_LINEUP: st->scrollY -= 24; break;
        case SB_LINEDOWN: st->scrollY += 24; break;
        case SB_PAGEUP: st->scrollY -= DLG_VIEW_H / 2; break;
        case SB_PAGEDOWN: st->scrollY += DLG_VIEW_H / 2; break;
        case SB_THUMBTRACK: st->scrollY = HIWORD(wp); break;
        }
        st->scrollY = std::clamp(st->scrollY, 0, maxS);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        int idx = dlgHit(st, x, y);
        st->selA = st->selB = idx;
        st->dragging = true;
        SetCapture(h);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (st->dragging) {
            int idx = dlgHit(st, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (idx != st->selB) { // 仅选中真正变化才重绘，避免持续刷新闪烁
                st->selB = idx;
                InvalidateRect(h, nullptr, FALSE);
            }
        }
        return 0;
    case WM_LBUTTONUP:
        if (st->dragging) { st->dragging = false; if (GetCapture() == h) ReleaseCapture(); }
        return 0;
    case WM_RBUTTONUP: { // 右击弹出复制菜单
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(h, &pt);
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, 9001, L"复制选中");
        AppendMenuW(menu, MF_STRING, 9002, L"复制全文");
        if (st->selA < 0 || st->selA == st->selB) EnableMenuItem(menu, 9001, MF_GRAYED | MF_BYCOMMAND);
        SetForegroundWindow(h);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, nullptr);
        DestroyMenu(menu);
        return 0;
    }
    case WM_LBUTTONDBLCLK: { // 双击选词
        int idx = dlgHit(st, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
        if (idx >= 0) {
            const auto& s = st->layout.displayText;
            int a = idx, b = idx;
            auto isWord = [](wchar_t c) { return iswalnum(c) || c == L'_'; };
            while (a > 0 && isWord(s[a - 1])) --a;
            while (b < (int)s.size() && isWord(s[b])) ++b;
            if (a == b) { a = idx; b = idx + 1; }
            st->selA = a; st->selB = b;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        int maxS = std::max(0, st->layout.contentH - DLG_VIEW_H);
        st->scrollY = std::clamp(st->scrollY - delta / 120 * 40, 0, maxS);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == 'C' && (GetKeyState(VK_CONTROL) & 0x8000)) { dlgCopy(h, st, false); return 0; }
        if (wp == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
            st->selA = 0; st->selB = (int)st->layout.displayText.size();
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        if (wp == VK_ESCAPE) { DestroyWindow(h); return 0; }
        return 0;
    case WM_COMMAND: {
        WORD cid = LOWORD(wp);
        if (cid == 3) { DestroyWindow(h); return 0; }
        if (cid == 2 || cid == 9002) { dlgCopy(h, st, true); return 0; } // 复制全文
        if (cid == 9001) { dlgCopy(h, st, false); return 0; }            // 复制选中
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void showChatTextDialog(HWND parent, const std::wstring& text) {
    static bool registered = false;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = chatTextDlgProc;
        wc.hInstance = inst;
        wc.lpszClassName = L"TraeRelayChatTextDlg";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
        if (RegisterClassW(&wc)) registered = true;
    }
    if (!registered) return;
    TextDlgState st;
    // 连续空行压成一行
    st.raw.reserve(text.size());
    bool lastNl = false;
    for (wchar_t ch : text) {
        if (ch == L'\r') continue;
        if (ch == L'\n') { if (lastNl) continue; lastNl = true; }
        else lastNl = false;
        st.raw.push_back(ch);
    }
    // 定位到 exe 主窗口正中
    int w = DLG_W, hgt = DLG_H, px = 200, py = 150;
    RECT pr{};
    if (parent && GetWindowRect(parent, &pr)) {
        px = pr.left + (pr.right - pr.left - w) / 2;
        py = pr.top + (pr.bottom - pr.top - hgt) / 2;
    }
    HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME, L"TraeRelayChatTextDlg", L"消息全文（Markdown · 可选中复制）",
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        px, py, w, hgt, parent, nullptr, inst, &st);
    if (!h) return;
    EnableWindow(parent, FALSE);
    SetForegroundWindow(h);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (msg.message == WM_KEYUP && msg.hwnd != h) continue;
        if (msg.message == WM_QUIT) break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    EnableWindow(parent, TRUE);
    SetForegroundWindow(parent);
}
} // namespace

void WindowController::createChatControls() {
    if (!pageChat_) return;
    DWORD common = WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS;

    chatInput_ = CreateWindowExW(0, L"EDIT", L"",
        common | ES_MULTILINE | ES_AUTOVSCROLL | ES_AUTOHSCROLL | WS_VSCROLL,
        0, 0, 0, 0, pageChat_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CHAT_INPUT)),
        GetModuleHandleW(nullptr), nullptr);
    SendMessageW(chatInput_, EM_SETLIMITTEXT, 1 * 1024 * 1024, 0);
    // 灰色占位提示
    SendMessageW(chatInput_, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"请输入问题（Enter 发送，Shift+Enter 换行）"));

    chatModel_ = makeControl(pageChat_, L"模型", WS_VISIBLE | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED |
                             CBS_HASSTRINGS | WS_VSCROLL, IDC_CHAT_MODEL);
    chatSend_ = makeControl(pageChat_, L"发送", WS_VISIBLE | BS_OWNERDRAW | BS_NOTIFY, IDC_CHAT_SEND);

    // Enter 发送；Shift+Enter 换行（TRAE 习惯）
    SetWindowSubclass(chatInput_, [](HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) -> LRESULT {
        if (msg == WM_KEYDOWN && wp == VK_RETURN) {
            bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (!shift) { // Enter（无 Shift）→ 发送
                auto* self = reinterpret_cast<WindowController*>(GetWindowLongPtrW(GetParent(h), GWLP_USERDATA));
                if (self) self->sendChat();
                return 0;
            }
            // Shift+Enter → 手动插入换行（不依赖 EDIT 默认，确保生效）
            SendMessageW(h, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L"\r\n"));
            return 0;
        }
        return DefSubclassProc(h, msg, wp, lp);
    }, IDC_CHAT_INPUT, 0);
}

void WindowController::layoutChatPage() {
    if (!pageChat_ || !chatInput_) return;
    // 逻辑像素：place() 内部还会按 DPI 缩放一次。
    int w = logicalWidth(pageChat_);
    int h = logicalHeight(pageChat_);
    if (w <= 0 || h <= 0) return;

    const int pad = 24, bottomH = 132, gap = 10;
    const int sendW = 96, btnH = 34, modelW = 200, rowH = 34;
    int inputY = h - bottomH - pad;
    int fullW = w - 2 * pad;

    // 输入框占满上方整行；模型选择 + 发送在下方同一行（TRAE 风格）
    int inputH = bottomH - gap - rowH - gap;
    place(pageChat_, chatInput_, { pad, inputY, fullW, inputH });
    int rowY = inputY + inputH + gap;
    place(pageChat_, chatModel_, { pad, rowY, modelW, rowH });
    place(pageChat_, chatSend_, { pad + fullW - sendW, rowY, sendW, btnH }); // 发送靠右
}

void WindowController::scrollChat(int deltaLines) {
    chatAutoScroll_ = false;
    chatScroll_ = std::max(0, chatScroll_ + deltaLines * 60);
    InvalidateRect(pageChat_, nullptr, FALSE);
}

void WindowController::paintChatPage(visual::Canvas& dc, int width, int height) {
    // 底部：输入框占满整行的外框（模型/发送在下一行，由控件自绘）
    const int pad = 24, bottomH = 132, gap = 10;
    const int rowH = 34;
    int inputY = height - bottomH - pad;
    int fullW = width - 2 * pad;
    int inputH = bottomH - gap - rowH - gap;
    dc.roundRect(R{ pad - 2, inputY - 2, fullW + 4, inputH + 4 },
                 10.f, C_SURFACE, C_BORDER, 1.f);

    R area = chatMessageRect(width, height); // 局部静态函数
    if (chatView_.empty()) {
        destroyChatBubbleEdits();
        dc.text(L"在下方输入问题，回车或点“发送”。回复会逐字显示，历史保存在 chats 文件夹。",
                R{ area.x + 8, area.y + 12, area.w - 16, 30 }, FSmall, C_MUTED,
                { TextAlign::Center, TextVertical::Top, false, false });
        return;
    }

    int totalH = 0;
    auto lays = computeChatLayouts(dc, chatView_, area, chatScroll_, &totalH);
    int maxScroll = std::max(0, totalH - area.h);
    if (chatAutoScroll_) chatScroll_ = maxScroll;
    else chatScroll_ = std::min(chatScroll_, maxScroll);
    // 滚动值可能变化，重算一次布局
    lays = computeChatLayouts(dc, chatView_, area, chatScroll_, &totalH);

    dc.pushClip(area);
    const int avatarW = 26;
    for (size_t i = 0; i < lays.size(); ++i) {
        const auto& L = lays[i];
        if (L.y + L.h < area.y || L.y > area.y + area.h) continue;
        if (L.user) {
            dc.roundRect(R{ L.x, L.y, L.w, L.h }, 10.f, RGB(232, 235, 237), RGB(224, 228, 231), 1.f);
        } else {
            dc.roundRect(R{ L.x, L.y, L.w, L.h }, 10.f, C_SURFACE, C_BORDER, 1.f);
            dc.roundRect(R{ L.x + 10, L.y + 10, avatarW - 4, avatarW - 4 }, 5.f,
                         RGB(47, 63, 59), CLR_INVALID, 0.f);
            dc.text(L"T", R{ L.x + 10, L.y + 10, avatarW - 4, avatarW - 4 }, FSmall,
                    RGB(255, 255, 255), { TextAlign::Center, TextVertical::Center, false, false });
        }
        // Markdown 富文本：标题/加粗/行内代码正确渲染
        paintMarkdown(dc, normalizeChatText(chatView_[i].content), R{ L.tx, L.ty, L.tw, L.th });
        // 气泡下方复制按钮（TRAE 风格，不遮挡文字）
        R cb = copyButtonRect(L);
        bool copied = (chatCopiedIndex_ == i);
        dc.roundRect(cb, 6.f, copied ? RGB(221, 242, 235) : C_SURFACE,
                     copied ? C_ACCENT : C_BORDER, 1.f);
        dc.text(copied ? L"✓ 已复制" : L"复制", cb, FSmall,
                copied ? C_ACCENT_INK : C_MUTED,
                { TextAlign::Center, TextVertical::Center, false, false });
        // assistant 气泡：复制按钮右侧显示 "模型 · 时间"
        if (!L.user && (!chatView_[i].model.empty() || !chatView_[i].time.empty())) {
            std::wstring meta = toWide(chatView_[i].model);
            if (!chatView_[i].model.empty() && !chatView_[i].time.empty()) meta += L" · ";
            meta += toWide(chatView_[i].time);
            dc.text(meta, R{ cb.x + cb.w + 8, cb.y, 320, cb.h }, FSmall, C_MUTED,
                    { TextAlign::Left, TextVertical::Center, false, true });
        }
        // "网页复制"按钮：点击后用浏览器打开带 Markdown 的网页
        R wb = webCopyButtonRect(L);
        if (wb.x + wb.w <= area.x + area.w) {
            dc.roundRect(wb, 6.f, C_SURFACE, C_BORDER, 1.f);
            dc.text(L"网页复制", wb, FSmall, C_MUTED,
                    { TextAlign::Center, TextVertical::Center, false, false });
        }
    }
    dc.popClip();

    // 右侧细滚动条（TRAE 风格）：仅内容超出时显示，可点击/拖动。
    chatMaxScroll_ = maxScroll;
    const int trackW = 6;
    chatTrackX_ = area.x + area.w + 4; // 放在消息区右缘之外，不压气泡
    chatTrackY_ = area.y;
    chatTrackW_ = trackW;
    chatTrackH_ = area.h;
    if (maxScroll > 0) {
        int minThumb = 36;
        chatThumbH_ = std::max(minThumb, area.h * area.h / std::max(1, totalH));
        chatThumbH_ = std::min(chatThumbH_, area.h);
        int travel = area.h - chatThumbH_;
        chatThumbY_ = area.y + (int)(travel * (float)chatScroll_ / (float)std::max(1, maxScroll));
        dc.roundRect(R{ chatTrackX_, chatTrackY_, trackW, area.h }, 3.f, RGB(240, 242, 241), CLR_INVALID, 0.f);
        dc.roundRect(R{ chatTrackX_, chatThumbY_, trackW, chatThumbH_ }, 3.f, RGB(190, 198, 194), CLR_INVALID, 0.f);
    } else {
        chatThumbH_ = 0;
        chatThumbY_ = area.y;
    }

    // 移除 EDIT 叠加：始终保持纯自绘，避免卡顿与串绘。
}

void WindowController::syncChatBubbleEdits(int width, int height, float /*scrollTop*/) {
    HDC screen = GetDC(pageChat_);
    if (!screen) return;
    RECT client{}; GetClientRect(pageChat_, &client);
    Canvas dc(pageChat_, screen, client, C_CANVAS);
    R area = chatMessageRect(width, height);
    int totalH = 0;
    auto lays = computeChatLayouts(dc, chatView_, area, chatScroll_, &totalH);
    ReleaseDC(pageChat_, screen);

    // 数量对齐：多则销毁，少则创建
    while (chatBubbleEdits_.size() > chatView_.size()) {
        DestroyWindow(chatBubbleEdits_.back());
        chatBubbleEdits_.pop_back();
    }
    while (chatBubbleEdits_.size() < chatView_.size()) {
        size_t idx = chatBubbleEdits_.size();
        HWND ed = CreateWindowExW(0, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY | ES_NOHIDESEL,
            0, 0, 0, 0, pageChat_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CHAT_BUBBLE_BASE + (int)idx)),
            GetModuleHandleW(nullptr), nullptr);
        SendMessageW(ed, EM_SETLIMITTEXT, 2 * 1024 * 1024, 0);
        SendMessageW(ed, WM_SETFONT, reinterpret_cast<WPARAM>(ctrlFont(FBody)), TRUE);
        chatBubbleEdits_.push_back(ed);
    }

    UINT dpi = dpi::forWindow(pageChat_);
    for (size_t i = 0; i < lays.size(); ++i) {
        const auto& L = lays[i];
        HWND ed = chatBubbleEdits_[i];
        // 更新文本（仅当不同）
        std::wstring wt = toWide(chatView_[i].content);
        int tlen = GetWindowTextLengthW(ed);
        if (tlen != (int)wt.size() || (tlen && GetWindowTextW(ed, nullptr, 0) == 0)) {
            SetWindowTextW(ed, wt.c_str());
        } else {
            std::wstring cur(tlen, L'\0');
            GetWindowTextW(ed, cur.data(), tlen + 1);
            if (cur != wt) SetWindowTextW(ed, wt.c_str());
        }
        // 物理坐标；EDIT 文字区比自绘略宽/高，避免 GDI 换行差异导致裁字。
        RECT r{ MulDiv(L.tx, dpi, 96), MulDiv(L.ty, dpi, 96),
                MulDiv(L.tx + L.tw + 2, dpi, 96), MulDiv(L.ty + L.th + 4, dpi, 96) };
        bool visible = (L.y + L.h >= area.y && L.y <= area.y + area.h) &&
                       (activePage_ == PAGE_CHAT);
        SetWindowPos(ed, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_NOZORDER | (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    }
}

void WindowController::destroyChatBubbleEdits() {
    for (HWND h : chatBubbleEdits_) if (h) DestroyWindow(h);
    chatBubbleEdits_.clear();
}

void WindowController::copyChatMessage(size_t index) {
    if (index >= chatView_.size()) return;
    // 单击"复制"：直接复制全文 + 绿色"已复制"提示
    std::wstring text = toWide(chatView_[index].content);
    if (OpenClipboard(pageChat_)) {
        EmptyClipboard();
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
        if (mem) {
            wchar_t* p = (wchar_t*)GlobalLock(mem);
            memcpy(p, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(mem);
            SetClipboardData(CF_UNICODETEXT, mem);
        }
        CloseClipboard();
    }
    chatCopiedIndex_ = index;
    chatCopiedAt_ = GetTickCount();
    SetTimer(hwnd_, kTimerChatCopied, 1200, nullptr);
    if (pageChat_) InvalidateRect(pageChat_, nullptr, FALSE);
}

void WindowController::openChatTextDialog(size_t index) {
    if (index >= chatView_.size()) return;
    showChatTextDialog(pageChat_, toWide(chatView_[index].content));
}

bool WindowController::hitChatBubble(int px, int py, float /*scrollTop*/, size_t* outIndex) {
    HDC screen = GetDC(pageChat_);
    if (!screen) return false;
    RECT client{}; GetClientRect(pageChat_, &client);
    Canvas dc(pageChat_, screen, client, C_CANVAS);
    R area = chatMessageRect(logicalWidth(pageChat_), logicalHeight(pageChat_));
    int totalH = 0;
    auto lays = computeChatLayouts(dc, chatView_, area, chatScroll_, &totalH);
    ReleaseDC(pageChat_, screen);
    for (size_t i = 0; i < lays.size(); ++i) {
        const auto& L = lays[i];
        if (px >= L.x && px <= L.x + L.w && py >= L.y && py <= L.y + L.h) {
            if (outIndex) *outIndex = i;
            return true;
        }
    }
    return false;
}

bool WindowController::hitChatCopy(int px, int py, int ax, int ay, int aw, int ah,
                                   float /*scrollTop*/, size_t* outIndex) {
    (void)ax; (void)ay; (void)aw; (void)ah;
    HDC screen = GetDC(pageChat_);
    if (!screen) return false;
    RECT client{}; GetClientRect(pageChat_, &client);
    Canvas dc(pageChat_, screen, client, C_CANVAS);
    R area = chatMessageRect(logicalWidth(pageChat_), logicalHeight(pageChat_));
    int totalH = 0;
    auto lays = computeChatLayouts(dc, chatView_, area, chatScroll_, &totalH);
    ReleaseDC(pageChat_, screen);
    for (size_t i = 0; i < lays.size(); ++i) {
        const auto& L = lays[i];
        R cb = copyButtonRect(L);
        if (px >= cb.x && px <= cb.x + cb.w && py >= cb.y && py <= cb.y + cb.h) {
            if (outIndex) *outIndex = i;
            return true;
        }
    }
    return false;
}

bool WindowController::hitChatWebCopy(int px, int py, float /*scrollTop*/, size_t* outIndex) {
    HDC screen = GetDC(pageChat_);
    if (!screen) return false;
    RECT client{}; GetClientRect(pageChat_, &client);
    Canvas dc(pageChat_, screen, client, C_CANVAS);
    R area = chatMessageRect(logicalWidth(pageChat_), logicalHeight(pageChat_));
    int totalH = 0;
    auto lays = computeChatLayouts(dc, chatView_, area, chatScroll_, &totalH);
    ReleaseDC(pageChat_, screen);
    for (size_t i = 0; i < lays.size(); ++i) {
        R wb = webCopyButtonRect(lays[i]);
        if (wb.x + wb.w > area.x + area.w) continue;
        if (px >= wb.x && px <= wb.x + wb.w && py >= wb.y && py <= wb.y + wb.h) {
            if (outIndex) *outIndex = i;
            return true;
        }
    }
    return false;
}

// 简易 Markdown → HTML（标题/加粗/行内代码/换行），并转义 HTML 特殊字符
static std::string mdToHtml(const std::string& utf8) {
    std::wstring w = toWide(utf8);
    auto esc = [](const std::wstring& s) {
        std::wstring o;
        for (wchar_t c : s) {
            if (c == L'&') o += L"&amp;";
            else if (c == L'<') o += L"&lt;";
            else if (c == L'>') o += L"&gt;";
            else o.push_back(c);
        }
        return o;
    };
    std::wstring out;
    size_t i = 0;
    while (i < w.size()) {
        wchar_t c = w[i];
        if (c == L'\r') { ++i; continue; }
        if (c == L'\n') { out += L"<br>"; ++i; continue; }
        // 标题：# / ## / ###
        if (c == L'#') {
            size_t j = i; int n = 0;
            while (j < w.size() && w[j] == L'#') { ++n; ++j; }
            if (j < w.size() && w[j] == L' ' && n <= 6) {
                out += L"<h" + std::to_wstring(n) + L">";
                size_t e = w.find(L'\n', j + 1);
                if (e == std::wstring::npos) e = w.size();
                out += esc(w.substr(j + 1, e - j - 1));
                out += L"</h" + std::to_wstring(n) + L">";
                i = e; continue;
            }
        }
        // 加粗 **...**
        if (c == L'*' && i + 1 < w.size() && w[i + 1] == L'*') {
            size_t e = w.find(L"**", i + 2);
            if (e != std::wstring::npos) {
                out += L"<strong>" + esc(w.substr(i + 2, e - i - 2)) + L"</strong>";
                i = e + 2; continue;
            }
        }
        // 行内代码 `...`
        if (c == L'`') {
            size_t e = w.find(L'`', i + 1);
            if (e != std::wstring::npos) {
                out += L"<code>" + esc(w.substr(i + 1, e - i - 1)) + L"</code>";
                i = e + 1; continue;
            }
        }
        out += esc(std::wstring(1, c));
        ++i;
    }
    return toUtf8(out);
}

void WindowController::openChatWebCopy(size_t index) {
    if (index >= chatView_.size()) return;
    std::wstring textW = toWide(chatView_[index].content);
    // 复制到剪贴板
    if (OpenClipboard(pageChat_)) {
        EmptyClipboard();
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (textW.size() + 1) * sizeof(wchar_t));
        if (mem) {
            wchar_t* p = (wchar_t*)GlobalLock(mem);
            memcpy(p, textW.c_str(), (textW.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(mem);
            SetClipboardData(CF_UNICODETEXT, mem);
        }
        CloseClipboard();
    }
    // 生成 HTML 到 chats 目录（用宽字符路径，兼容中文目录名）
    std::string html = mdToHtml(chatView_[index].content);
    std::string body =
        "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
        "<title>消息全文</title><style>"
        "body{font-family:'Segoe UI','Microsoft YaHei',sans-serif;max-width:820px;margin:40px auto;padding:0 24px;"
        "color:#222;line-height:1.7;background:#fafafa}pre{white-space:pre-wrap}"
        "code{background:#eef1f0;padding:1px 5px;border-radius:4px;font-family:Consolas,monospace}"
        "h1,h2,h3{color:#1a7f5a}button{padding:8px 18px;background:#0a8f5b;color:#fff;border:0;"
        "border-radius:6px;cursor:pointer;font-size:14px;margin-bottom:18px}"
        "</style></head><body>"
        "<button onclick=\"navigator.clipboard.writeText(document.getElementById('c').innerText).then(()=>this.innerText='已复制')\">复制全文</button>"
        "<div id=\"c\">" + html + "</div></body></html>";
    std::wstring wpath = toWide(exeDir() + "\\chats") + L"\\message-" + std::to_wstring(GetTickCount()) + L".html";
    HANDLE hf = CreateFileW(wpath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(hf, body.data(), (DWORD)body.size(), &written, nullptr);
        CloseHandle(hf);
        ShellExecuteW(nullptr, L"open", wpath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

void WindowController::appendChatText(const std::string& utf8) {
    if (chatView_.empty() || chatView_.back().role != "assistant") {
        chatView_.push_back({ "assistant", "" });
    }
    chatView_.back().content += utf8;
    chatAutoScroll_ = true;
    // 流式高频 delta 节流：最多每 80ms 重绘一次，避免每个字都整页重排卡死。
    DWORD now = GetTickCount();
    if (pageChat_ && now - chatLastPaint_ >= 80) {
        chatLastPaint_ = now;
        InvalidateRect(pageChat_, nullptr, FALSE);
    }
}

LRESULT WindowController::onChatDelta(WPARAM wp, LPARAM lp) {
    // 线程 new std::string → 主线程按 std::string* 取回并释放
    auto* s = reinterpret_cast<std::string*>(wp);
    if (s) { appendChatText(*s); delete s; }
    return 0;
}

LRESULT WindowController::onChatDone(WPARAM wp, LPARAM lp) {
    chatBusy_.store(false);
    if (chatSend_) { setControlText(chatSend_, L"发送"); enableControl(chatSend_, true); }
    if (pageChat_) InvalidateRect(pageChat_, nullptr, FALSE); // 强制显示最后一段
    flushChatHistory();
    return 0;
}

void WindowController::flushChatHistory() {
    try {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::u8path(chatDir()), ec);
        if (ec) return;
        // 全量覆盖写入 chatView_（含 model/time），避免 append 重复、也保住模型·时间标注
        std::ofstream out(std::filesystem::u8path(chatHistoryPath()), std::ios::binary | std::ios::trunc);
        if (!out) return;
        for (const auto& m : chatView_) {
            Json j = Json::object();
            j.set("role", Json(m.role));
            j.set("content", Json(m.content));
            j.set("model", Json(m.model));
            j.set("time", Json(m.time));
            out << j.dump() << "\n";
        }
        out.flush();
        chatHistory_.clear();
    } catch (...) { /* 落盘失败不影响对话 */ }
}

void WindowController::loadChatHistory() {
    try {
        std::ifstream in(std::filesystem::u8path(chatHistoryPath()), std::ios::binary);
        std::string line;
        while (std::getline(in, line)) {
            Json j;
            if (!Json::parse(line, j)) continue;
            std::string role = j.get("role", Json("")).asString();
            std::string content = j.get("content", Json("")).asString();
            std::string model = j.get("model", Json("")).asString();
            std::string time = j.get("time", Json("")).asString();
            chatView_.push_back({ role == "user" ? "user" : "assistant", content, model, time });
        }
        chatAutoScroll_ = true;
    } catch (...) { /* 读取失败忽略 */ }

    if (!chatModel_) return;
    ComboBox_ResetContent(chatModel_);
    auto models = ModelCatalog::instance().cached();
    int selected = 0;
    for (size_t i = 0; i < models.size(); ++i) {
        int idx = ComboBox_AddString(chatModel_, toWide(models[i].configName).c_str());
        if (models[i].configName == "deepseek-v4.1-flash") selected = idx;
    }
    if (ComboBox_GetCount(chatModel_) == 0)
        ComboBox_AddString(chatModel_, L"deepseek-v4.1-flash");
    ComboBox_SetCurSel(chatModel_, selected);
}

// ===== 工具调用执行引擎：解析模型输出的 <tool_call> 并执行（python / shell） =====
// 运行一个控制台程序并捕获 stdout+stderr（同步，带超时）
static std::string runCommandCapture(const std::wstring& cmdLine, const std::wstring& workDir, DWORD timeoutMs = 15000) {
    SECURITY_ATTRIBUTES sa{}; sa.nLength = sizeof(sa); sa.bInheritHandle = TRUE; sa.lpSecurityDescriptor = nullptr;
    HANDLE hOutR = nullptr, hOutW = nullptr;
    if (!CreatePipe(&hOutR, &hOutW, &sa, 0)) return "[错误] 无法创建管道";
    SetHandleInformation(hOutR, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.hStdOutput = hOutW; si.hStdError = hOutW; si.hStdInput = nullptr;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdLine;
    BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW,
                             nullptr, workDir.empty() ? nullptr : workDir.c_str(), &si, &pi);
    CloseHandle(hOutW);
    if (!ok) { CloseHandle(hOutR); return "[错误] 无法启动进程"; }
    std::string out;
    DWORD wait = WaitForSingleObject(pi.hProcess, timeoutMs);
    char buf[4096]; DWORD read = 0;
    // 先读一次可能残留的数据
    while (ReadFile(hOutR, buf, sizeof(buf) - 1, &read, nullptr) && read > 0) {
        buf[read] = 0; out += buf;
    }
    if (wait == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        out += "\n[超时] 执行超过 " + std::to_string(timeoutMs / 1000) + " 秒已终止";
    }
    CloseHandle(hOutR);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (out.empty()) out = "(无输出，执行完成)";
    return out;
}

// 解析 answer 里的 <tool_call> 并执行，返回执行报告（无 tool_call 返回空）
// 安全检查：拒绝一切删除/格式化/危险操作（用户明确不要删除）
static std::string checkSafe(const std::string& code) {
    std::string low = code;
    for (char& c : low) c = (char)tolower((unsigned char)c);
    static const char* danger[] = {
        "shutil.rmtree", "os.remove", "os.unlink", "os.rmdir", "send2trash",
        "remove-item", "removeitem", "del ", "rmdir", " rd ", "format ",
        "diskpart", "cipher /w", "rm -", "rm ", "unlink(", "truncate",
        "删除", "移除", "格式化", "清空", "清回收站"
    };
    for (auto kw : danger)
        if (low.find(kw) != std::string::npos)
            return std::string("[已拦截] 检测到危险删除/格式化操作，出于安全未执行：") + kw;
    return "";
}

// 从 answer 提取工具调用：支持 ① DSML ② <tool_call> ③ ```python 代码块
static std::vector<std::string> extractToolCodes(const std::string& answer) {
    std::vector<std::string> out;
    // ① DSML: <|DSML|>parameter name="command" string="true">CODE<|DSML|>parameter<|DSML|>
    size_t pos = 0;
    while (true) {
        size_t pb = answer.find("<|DSML|>parameter", pos);
        if (pb == std::string::npos) break;
        size_t gt = answer.find('>', pb);
        if (gt == std::string::npos) break;
        size_t pe = answer.find("<|DSML|>parameter", gt + 1);
        if (pe == std::string::npos) break;
        std::string code = answer.substr(gt + 1, pe - gt - 1);
        while (!code.empty() && (code.front() == '\n' || code.front() == '\r')) code.erase(code.begin());
        while (!code.empty() && (code.back() == '\n' || code.back() == '\r')) code.pop_back();
        if (!code.empty()) out.push_back(code);
        pos = pe + 8;
    }
    if (!out.empty()) return out;
    // ② <tool_call>...</tool_call>
    pos = 0;
    while (true) {
        size_t b = answer.find("<tool_call", pos);
        if (b == std::string::npos) break;
        size_t tagEnd = answer.find('>', b);
        if (tagEnd == std::string::npos) break;
        size_t e = answer.find("</tool_call>", tagEnd);
        if (e == std::string::npos) break;
        std::string code = answer.substr(tagEnd + 1, e - tagEnd - 1);
        while (!code.empty() && (code.front() == '\n' || code.front() == '\r')) code.erase(code.begin());
        if (!code.empty()) out.push_back(code);
        pos = e + 12;
    }
    if (!out.empty()) return out;
    // ③ ```python ... ``` 代码块
    pos = 0;
    while (true) {
        size_t b = answer.find("```python", pos);
        if (b == std::string::npos) b = answer.find("```py", pos);
        if (b == std::string::npos) break;
        size_t nl = answer.find('\n', b);
        if (nl == std::string::npos) break;
        size_t e = answer.find("```", nl + 1);
        if (e == std::string::npos) break;
        std::string code = answer.substr(nl + 1, e - nl - 1);
        if (!code.empty()) out.push_back(code);
        pos = e + 3;
    }
    return out;
}

static std::string executeToolCalls(const std::string& answer) {
    auto calls = extractToolCodes(answer);
    if (calls.empty()) return "";

    std::wstring workdir = toWide(exeDir());
    std::string report;
    int idx = 0;
    for (const auto& code : calls) {
        ++idx;
        report += "=== 工具调用 " + std::to_string(idx) + " ===\n";
        std::string unsafe = checkSafe(code);
        if (!unsafe.empty()) { report += unsafe + "\n\n"; continue; }
        // python 特征 → 写临时 .py 执行；否则当 cmd 命令
        bool looksPython = code.find("import ") != std::string::npos ||
                           code.find("print(") != std::string::npos ||
                           code.find("open(") != std::string::npos ||
                           code.find("def ") != std::string::npos ||
                           code.find("from ") != std::string::npos ||
                           code.find("PIL") != std::string::npos ||
                           code.find("Image") != std::string::npos;
        if (looksPython) {
            std::wstring pyPath = workdir + L"\\_toolcall_tmp.py";
            std::ofstream pf(std::filesystem::u8path(toUtf8(pyPath)), std::ios::binary);
            pf << code; pf.close();
            report += runCommandCapture(L"python \"" + pyPath + L"\"", workdir);
        } else {
            report += runCommandCapture(L"cmd.exe /c " + toWide(code), workdir);
        }
        report += "\n";
    }
    return report;
}

// 本地意图：识别"在桌面新建 txt / 创建文件"等指令并直接执行，返回回复文本；未命中返回空。
static std::string tryLocalIntent(const std::string& question) {
    std::wstring q = toWide(question);

    // 从消息里提取第一个 xxx.txt 形式的文件名（支持中文/英文/数字/下划线/连字符）
    auto findTxtName = [&](const std::wstring& s) -> std::wstring {
        size_t p = s.find(L".txt");
        if (p == std::wstring::npos) p = s.find(L".TXT");
        if (p == std::wstring::npos) return L"";
        // 从 .txt 往回找名字：只收 ASCII 字母/数字/下划线/连字符，遇到中文或空格即停
        // 这样"桌面新建生成456.txt" → "456.txt"，"创建abc.txt" → "abc.txt"
        size_t b = p;
        while (b > 0) {
            wchar_t c = s[b - 1];
            if ((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z') ||
                (c >= L'A' && c <= L'Z') || c == L'_' || c == L'-') --b;
            else break;
        }
        if (b == p) return L""; // .txt 前面没 ASCII 名字
        return s.substr(b, p - b + 4);
    };

    wchar_t desk[MAX_PATH]{};
    SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, desk);
    std::wstring deskDir(desk);
    auto fullPath = [&](const std::wstring& name) { return deskDir + L"\\" + name; };

    // ===== 指令1：写入内容（优先判断，因为"新建xxx.txt并写yyy"也要写）=====
    // 触发词：往/向/给 xxx.txt 写/写入 XXX；在 xxx.txt 写入 XXX；写入 xxx.txt：XXX
    size_t writePos = std::wstring::npos;
    for (auto kw : { L"写入", L"写内容", L"写上", L"写：" , L"写:" }) {
        size_t p = q.find(kw);
        if (p != std::wstring::npos) { writePos = p; break; }
    }
    // 也识别"往...txt写"
    bool hasWriteVerb = q.find(L"往") != std::wstring::npos &&
                        (q.find(L"写") != std::wstring::npos);
    if (writePos != std::wstring::npos || hasWriteVerb) {
        std::wstring name = findTxtName(q);
        if (!name.empty()) {
            // 提取要写的内容：优先冒号/引号后；否则"写/写入"之后
            std::wstring content;
            size_t colon = q.find(L"：");
            if (colon == std::wstring::npos) colon = q.find(L":");
            // 取最后一个写动词之后作为内容起点
            size_t wv = q.rfind(L"写入");
            if (wv == std::wstring::npos) wv = q.rfind(L"写");
            size_t start = (colon != std::wstring::npos && colon > (wv == std::wstring::npos ? 0 : wv)) ? colon + 1
                           : (wv != std::wstring::npos ? wv + (q.substr(wv, 2) == L"写入" ? 2 : 1) : std::wstring::npos);
            if (start != std::wstring::npos && start < q.size()) {
                // 去掉内容里紧跟的文件名/助词
                content = q.substr(start);
                while (!content.empty() && (content.front() == L' ' || content.front() == L'：' ||
                       content.front() == L':' || content.front() == L'"' || content.front() == L'"')) content.erase(content.begin());
            }
            if (content.empty()) content = L"你好，这是写入的内容。";
            std::wstring path = fullPath(name);
            // 若文件不存在先创建，存在则追加
            bool exists = (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES);
            HANDLE hf = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                    exists ? OPEN_EXISTING : CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf == INVALID_HANDLE_VALUE)
                return "写入失败，错误码：" + std::to_string(GetLastError());
            SetFilePointer(hf, 0, nullptr, FILE_END); // 追加到末尾
            std::string bytes = toUtf8(content) + "\n";
            DWORD written = 0;
            WriteFile(hf, bytes.data(), (DWORD)bytes.size(), &written, nullptr);
            CloseHandle(hf);
            return std::string(exists ? "已向桌面文件追加内容：" : "已新建并写入桌面文件：") + toUtf8(name) +
                   "\n写入内容：" + toUtf8(content) + "\n路径：" + toUtf8(path);
        }
    }

    // ===== 指令2：新建文件（含自定义名称）=====
    bool create = q.find(L"新建") != std::wstring::npos || q.find(L"创建") != std::wstring::npos ||
                  q.find(L"建一个") != std::wstring::npos || q.find(L"建个") != std::wstring::npos;
    bool isTxt = q.find(L"txt") != std::wstring::npos || q.find(L"TXT") != std::wstring::npos ||
                 q.find(L"文本文档") != std::wstring::npos;
    if (create && isTxt) {
        std::wstring name = findTxtName(q);
        if (name.empty()) name = L"新建文本文档.txt";
        std::wstring path = fullPath(name);
        HANDLE hf = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            if (err == ERROR_FILE_EXISTS)
                return "桌面上已存在同名文件：" + toUtf8(name) + "，未覆盖。";
            return "创建失败，错误码：" + std::to_string(err);
        }
        CloseHandle(hf); // 空文件
        return "已在桌面新建文本文件：" + toUtf8(name) + "\n完整路径：" + toUtf8(path);
    }
    return ""; // 未命中任何本地意图
}

void WindowController::sendChat() {
    if (chatBusy_.load() || !chatInput_) return;
    int len = GetWindowTextLengthW(chatInput_);
    if (len <= 0) return;
    std::wstring wbuf(static_cast<size_t>(len), L'\0');
    GetWindowTextW(chatInput_, wbuf.data(), len + 1);
    std::string question = toUtf8(wbuf);
    if (question.empty()) return;
    SetWindowTextW(chatInput_, L"");

    std::string model = "deepseek-v4.1-flash";
    if (chatModel_) {
        int sel = ComboBox_GetCurSel(chatModel_);
        if (sel >= 0) {
            wchar_t buf[512]{};
            ComboBox_GetLBText(chatModel_, sel, buf);
            std::string m = toUtf8(buf);
            auto pos = m.find(" · ");
            if (pos != std::string::npos) m = m.substr(0, pos);
            if (!m.empty()) model = m;
        }
    }

    chatView_.push_back({ "user", question, "", "" });
    // 预置 assistant 占位气泡，带上模型与时间（appendChatText 直接往它追加）
    chatView_.push_back({ "assistant", "", model, nowTimeString() });
    chatHistory_.push_back({ "user", question });
    chatAutoScroll_ = true;
    if (pageChat_) InvalidateRect(pageChat_, nullptr, FALSE);

    // 本地意图：桌面新建 txt 等，直接执行并跳过模型请求
    std::string localReply = tryLocalIntent(question);
    if (!localReply.empty()) {
        chatView_.back().content = localReply;
        chatHistory_.push_back({ "assistant", localReply });
        chatView_.back().model = "本地执行";
        flushChatHistory();
        return;
    }

    chatBusy_.store(true);
    setControlText(chatSend_, L"生成中…");
    enableControl(chatSend_, false);

    HWND hwnd = hwnd_;
    chatWorker_ = std::jthread([this, hwnd, model, question](std::stop_token) {
        auto cfg = settings::get();
        std::string url = "http://" + cfg->serviceHost + ":" + std::to_string(cfg->servicePort) + "/v1/chat/completions";

        Json msgUser = Json::object();
        msgUser.set("role", Json("user"));
        msgUser.set("content", Json(question));
        Json arr = Json::array();
        arr.push_back(msgUser);
        Json body = Json::object();
        body.set("model", Json(model));
        body.set("messages", arr);
        body.set("stream", Json(true));
        std::string payload = body.dump();

        http::Headers hd;
        hd.set("Content-Type", "application/json");
        hd.set("Authorization", "Bearer " + cfg->apiKey);

        std::string answer;
        auto stream = http::openStream("POST", url, hd, payload, 120000, 300000);
        if (!stream || !stream->error.empty()) {
            std::string* s = new std::string("\n[连接失败] " + (stream ? stream->error : "无法打开流"));
            PostMessageW(hwnd, WM_APP_CHAT_DELTA, reinterpret_cast<WPARAM>(s), 0);
        } else {
            std::string line;
            while (stream->readLine(line)) {
                if (line.rfind("data:", 0) != 0) continue;
                std::string chunk = line.substr(5);
                while (!chunk.empty() && (chunk.front() == ' ' || chunk.front() == '\t')) chunk.erase(chunk.begin());
                if (chunk == "[DONE]") break;
                Json obj;
                if (!Json::parse(chunk, obj)) continue;
                const Json* choices = obj.find("choices");
                if (!choices || !choices->isArray() || choices->empty()) continue;
                const Json& delta = choices->at(0).get("delta", Json::object());
                std::string content = delta.get("content", Json("")).asString();
                if (!content.empty()) {
                    answer += content;
                    std::string* s = new std::string(content);
                    PostMessageW(hwnd, WM_APP_CHAT_DELTA, reinterpret_cast<WPARAM>(s), 0);
                }
            }
        }
        if (!answer.empty()) chatHistory_.push_back({ "assistant", answer });
        // 检测并执行工具调用（DSML / <tool_call> / python代码块）：结果追加到当前气泡
        if (!extractToolCodes(answer).empty()) {
            std::string report = executeToolCalls(answer);
            if (!report.empty()) {
                std::string* s = new std::string("\n\n" + report);
                PostMessageW(hwnd, WM_APP_CHAT_DELTA, reinterpret_cast<WPARAM>(s), 0);
            }
        }
        PostMessageW(hwnd, WM_APP_CHAT_DONE, 0, 0);
    });
}

} // namespace ui
