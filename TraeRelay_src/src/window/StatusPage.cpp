#include "window/WindowController.h"
#include "app/Config.h"
#include "common/Stats.h"
#include "accounts/Saas.h"
#include "accounts/Storage.h"
#include <ctime>
#include <chrono>
#include <fstream>
#include <filesystem>
#include <vector>
#include <tlhelp32.h>

namespace ui {
using namespace visual;

namespace {

// ===== Trae 983 结果审核自动 patch =====
// Trae 客户端 main.js 里 handleAuditResult 会把审核结果广播给执行层导致命令被中断(983)。
// 这里自动把广播去掉（只保留日志），让结果审核不再中断命令。
// 动态定位 Trae 的 main.js（适配任何用户名/安装位置/中英文版）
static std::wstring traeMainJsPath() {
    static std::wstring cached;
    static bool resolved = false;
    if (resolved) return cached;
    resolved = true;
    std::vector<std::wstring> bases;
    // 1) LOCALAPPDATA 环境变量（最可靠，自动适配当前用户）
    wchar_t localAppData[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) > 0)
        bases.push_back(std::wstring(localAppData));
    // 2) 兜底：从 USERPROFILE 拼
    wchar_t userProfile[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"USERPROFILE", userProfile, MAX_PATH) > 0)
        bases.push_back(std::wstring(userProfile) + L"\\AppData\\Local");
    const wchar_t* rels[] = {
        L"\\Programs\\Trae CN\\resources\\app\\out\\main.js",   // 国内版
        L"\\Programs\\Trae\\resources\\app\\out\\main.js",      // 国际版
        L"\\Trae CN\\resources\\app\\out\\main.js",
        L"\\Programs\\Trae CN\\resources\\app\\out\\main.js",
    };
    for (const auto& base : bases) {
        for (auto rel : rels) {
            std::wstring p = base + rel;
            if (std::filesystem::exists(std::filesystem::path(p))) { cached = p; return cached; }
        }
    }
    // 找不到就返回国内版默认路径（后续 open 会失败并被识别为"未找到"）
    if (!bases.empty()) cached = bases[0] + rels[0];
    return cached;
}
#define TRAE_MAIN_JS (traeMainJsPath().c_str())
static const char* AUDIT_OLD =
    "handleAuditResult(t){this.logger.trace(\"[ICubeHandler] handleAuditResult\"),"
    "this.windowsMainService.sendToAll(oe.MAIN_TO_SANDBOX_SEND_AUDIT_RESULT,t)}";
static const char* AUDIT_NEW =
    "handleAuditResult(t){this.logger.trace(\"[ICubeHandler] handleAuditResult [PATCHED]\")}";

// 返回：0=已是patch状态, 1=本次刚patch成功, -1=失败/未找到
static int ensureTraeAuditPatch() {
    std::ifstream fin(TRAE_MAIN_JS, std::ios::binary);
    if (!fin.good()) return -1;
    std::string src((std::istreambuf_iterator<char>(fin)), std::istreambuf_iterator<char>());
    fin.close();
    if (src.find("[PATCHED") != std::string::npos) return 0; // 已 patch（宽松匹配，兼容旧标记 [PATCHED: ...]）
    size_t p = src.find(AUDIT_OLD);
    if (p == std::string::npos) return -1; // 代码结构变了，没匹配到
    // 备份原文件（仅一次）
    std::wstring bak = std::wstring(TRAE_MAIN_JS) + L".bak_before_auditpatch";
    if (!std::filesystem::exists(std::filesystem::path(bak))) {
        std::error_code ec;
        std::filesystem::copy_file(std::filesystem::path(TRAE_MAIN_JS), std::filesystem::path(bak), ec);
    }
    src.replace(p, strlen(AUDIT_OLD), AUDIT_NEW);
    std::ofstream fout(TRAE_MAIN_JS, std::ios::binary | std::ios::trunc);
    if (!fout.good()) return -1;
    fout.write(src.data(), (std::streamsize)src.size());
    fout.close();
    return 1;
}

// 取 main.js 文件最后修改时间（FILETIME 64位，与进程启动时间同纪元/同单位）
static unsigned long long traeMainJsMtime() {
    HANDLE hf = CreateFileW(TRAE_MAIN_JS, GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return 0;
    FILETIME wt{}, ct{}, at{};
    unsigned long long t = 0;
    if (GetFileTime(hf, &ct, &at, &wt))
        t = ((unsigned long long)wt.dwHighDateTime << 32) | wt.dwLowDateTime;
    CloseHandle(hf);
    return t;
}

// 取 Trae CN.exe 最早进程启动时间（FILETIME 转 64位），无进程返回 0
static unsigned long long traeProcessStartTime() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{}; pe.dwSize = sizeof(pe);
    unsigned long long earliest = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"Trae CN.exe") == 0) {
                HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                if (hp) {
                    FILETIME ct, et, kt, ut;
                    if (GetProcessTimes(hp, &ct, &et, &kt, &ut)) {
                        unsigned long long t = ((unsigned long long)ct.dwHighDateTime << 32) | ct.dwLowDateTime;
                        if (earliest == 0 || t < earliest) earliest = t;
                    }
                    CloseHandle(hp);
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return earliest;
}
// 升权是否启用：按 EXE 同目录绝对路径读取（与 Facade 注入逻辑一致），
// 避免开机自启动时工作目录非 exe 目录导致误判未启用。
bool elevationActive() {
    std::ifstream f(std::filesystem::u8path(exeDir()) / L"system.md", std::ios::binary);
    if (!f.good()) return false;
    f.seekg(0, std::ios::end);
    return f.tellg() > 3;
}

std::wstring formatCreditsConsumed(double credits) {
    wchar_t text[64]{};
    swprintf(text, 64, L"%.2f", credits);
    return text;
}

std::wstring formatTokens(long long tokens) {
    double value = static_cast<double>(tokens);
    const wchar_t* units[] = { L"", L"K", L"M", L"B" };
    int unit = 0;
    // Promote rounded values instead of displaying 1000.0K.
    while (unit < 3 && value >= 999.95) {
        value /= 1000.0;
        ++unit;
    }
    wchar_t text[64]{};
    swprintf(text, 64, L"%.1f%s", value, units[unit]);
    return text;
}

void updateApiKeyControls(HWND page, bool allowAny) {
    for (int id : { IDC_ED_APIKEY, IDC_BTN_COPY, IDC_BTN_RESETKEY }) {
        HWND control = GetDlgItem(page, id);
        enableControl(control, !allowAny);
        InvalidateRect(control, nullptr, FALSE);
    }
    invalidateField(page, GetDlgItem(page, IDC_ED_APIKEY));
}
} // namespace

// 供定时器轮询：当前是否需要重启 Trae 才生效（无 Trae/未patch 返回 false）
bool auditNeedRestart() {
    unsigned long long patchTicks = traeMainJsMtime();
    unsigned long long traeStart = traeProcessStartTime();
    return (traeStart != 0 && patchTicks != 0 && traeStart < patchTicks);
}

void WindowController::paintStatusPage(Canvas& dc, int width, int) {
    paintPageHeader(dc, width, L"运行总览");

    // 升权状态徽章（页头右侧）：system.md 存在 = 上帝模式已启用
    {
        std::wstring badge;
        bool elevated = elevationActive();
        if (elevated) badge = L"● 当前：上帝模式（升权已启用）";
        else         badge = L"○ 升权未启用（未找到 system.md）";
        const int badgeW = 250;
        const int bx = 160;
        dc.roundRect({ bx, 28, badgeW, 30 }, 15.0f,
                     elevated ? C_ACCENT_SOFT : C_ROW_STRIPE,
                     elevated ? C_ACCENT : C_BORDER, 1.0f);
        drawText(dc, badge, { bx + 10, 28, badgeW - 10, 30 }, FSmall,
                 elevated ? C_ACCENT_INK : C_MUTED, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    }

    // TRAE 审核状态徽章：exe 启动时自动 patch 结果审核，智能提示是否需重启
    {
        static int patchState = -2; // -2=未检测, -1=失败, 0=已patch, 1=本次刚patch
        if (patchState == -2) patchState = ensureTraeAuditPatch();

        bool needRestart = false;
        std::wstring auditTip;
        if (patchState == -1) {
            auditTip = L"○ 未找到 TRAE 客户端（结果审核 patch 未应用）";
        } else {
            needRestart = auditNeedRestart();
            auditTip = needRestart ? L"● 结果审核已去除，需重启 TRAE 生效"
                                   : L"● TRAE结果审核已去掉｜输入审核去不掉，建议换成图片";
        }
        const int tipX = 490, tipW = 400;
        dc.roundRect({ tipX, 28, tipW, 30 }, 15.0f,
                     needRestart ? C_ROW_STRIPE : C_ACCENT_SOFT,
                     needRestart ? C_BORDER : C_ACCENT, 1.0f);
        drawText(dc, auditTip, { tipX + 10, 28, tipW - 14, 30 }, FSmall,
                 needRestart ? C_MUTED : C_ACCENT_INK,
                 DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    }

    // —— 当前账号：状态 / 积分 / 今日 Token / 今日积分消耗 ——
    R acct = accountCard(width);
    paintPanel(dc, acct.x, acct.y, acct.w, acct.h);
    paintGroupLabel(dc, 60, 94, L"当前账号");
    auto& pool = AccountPool::instance();
    auto accounts = pool.accounts();
    if (accounts.empty()) {
        drawText(dc, L"未启用账号",
                 { 60, 124, width - 120, 30 }, FMetric, C_TEXT,
                 DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        drawText(dc, L"请在凭据管理中加载默认目录或网页登录，并启用一个账号",
                 { 60, 172, width - 120, 26 }, FSmall, C_MUTED,
                 DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    } else {
        auto account = accounts.front();
        std::wstring nickname = toWide(credentials::displayName(*account));
        const bool enterprise = account->auth.isSaas();
        if (enterprise) nickname += L" · 企业 SaaS";
        if (nickname.empty()) nickname = L"未命名账号";
        drawText(dc, nickname, { 60, 120, width - 360, enterprise ? 26 : 32 }, FMetricSemibold, C_TEXT,
                 DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        // 沿用四列间距，企业账号仅显示状态和今日 Token。
        const int columnWidth = (width - 120) / 4;
        const int valueWidth = columnWidth - 20;
        const int creditsX = 60 + columnWidth;
        const int tokensX = 60 + columnWidth * (enterprise ? 1 : 2);
        const int consumedX = 60 + columnWidth * 3;
        const auto today = stats::usageToday();
        paintGroupLabel(dc, 60, 164, L"状态");
        paintGroupLabel(dc, tokensX, 164, L"今日 Token");
        if (!enterprise) {
            paintGroupLabel(dc, creditsX, 164, L"积分");
            paintGroupLabel(dc, consumedX, 164, L"今日积分消耗");
        }
        const bool queued = account->queued.load() > 0;
        const bool active = account->active.load() > 0;
        const wchar_t* stateText = queued ? L"排队中" : active ? L"请求中" : L"正常";
        COLORREF stateColor = queued ? C_QUEUED : active ? C_REQUEST : C_ACCENT;
        dc.ellipse({62, 194, 8, 8}, stateColor);
        drawText(dc, stateText, { 78, 182, valueWidth - 18, 32 }, FBody, C_TEXT,
                 DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        if (!enterprise) {
            double amount = account->credits.load();
            std::wstring credits = L"--";
            if (amount >= 0) {
                wchar_t buf[64]{};
                swprintf(buf, 64, L"%.2f", amount);
                credits = buf;
            }
            drawText(dc, credits, { creditsX, 180, valueWidth, 32 }, FMetricSemibold, C_TEXT,
                     DT_LEFT | DT_SINGLELINE | DT_VCENTER);
            drawText(dc, formatCreditsConsumed(today.creditsConsumed),
                     { consumedX, 180, valueWidth, 32 }, FMetricSemibold, C_TEXT,
                     DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        }
        drawText(dc, formatTokens(today.tokens),
                 { tokensX, 180, valueWidth, 32 }, FMetricSemibold, C_TEXT,
                 DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    }

    // —— 本地端点与密钥 ——
    R card = endpointCard(width);
    paintPanel(dc, card.x, card.y, card.w, card.h);
    paintGroupLabel(dc, 60, 258, L"本地端点");
    drawText(dc, L"端点", { 60, 284, 44, 32 }, FBody, C_MUTED,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    drawText(dc, L"密钥", { 60, 330, 44, 32 }, FBody, C_MUTED,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    paintField(dc, pageStatus_, IDC_ED_BASEURL);
    paintField(dc, pageStatus_, IDC_ED_APIKEY);
    paintModelSettings(dc, width);
}

void WindowController::layoutStatusPage() {
    int width = logicalWidth(pageStatus_);
    // 端点卡：字段外框来自几何源，控件按 EDIT 规则内缩、垂直居中
    placeField(pageStatus_, IDC_ED_BASEURL);
    place(pageStatus_, GetDlgItem(pageStatus_, IDC_BTN_COPYURL), { width - 92, 284, 32, 32 });
    placeField(pageStatus_, IDC_ED_APIKEY);
    place(pageStatus_, GetDlgItem(pageStatus_, IDC_BTN_COPY), { width - 224, 330, 32, 32 });
    place(pageStatus_, GetDlgItem(pageStatus_, IDC_BTN_RESETKEY), { width - 184, 330, 32, 32 });
    place(pageStatus_, GetDlgItem(pageStatus_, IDC_CHK_ANYKEY), { width - 140, 332, 80, 28 });
    place(pageStatus_, GetDlgItem(pageStatus_, IDC_ST_KEYHINT), { 160, 257, width - 370, 22 });
    // 账号卡：操作按钮在卡右上
    place(pageStatus_, GetDlgItem(pageStatus_, IDC_BTN_CREDITS), { width - 262, 94, 100, 32 });
    place(pageStatus_, GetDlgItem(pageStatus_, IDC_BTN_CHECKIN), { width - 156, 94, 96, 32 });
    // 升权状态问号（页头徽章右侧）
    place(pageStatus_, GetDlgItem(pageStatus_, IDC_BTN_ELEV_HELP), { 418, 28, 28, 30 });
    layoutModelSettings();
}

std::wstring WindowController::baseUrlText() {
    auto& cfg = Config::instance();
    return L"http://" + toWide(cfg.serviceHost) + L":" + std::to_wstring(cfg.servicePort) + L"/v1";
}

void WindowController::createStatusControls() {
    auto& cfg = Config::instance();
    makeControl(pageStatus_, L"刷新用量", WS_VISIBLE | BS_OWNERDRAW | BS_NOTIFY, IDC_BTN_CREDITS);
    makeControl(pageStatus_, L"立即签到", WS_VISIBLE | BS_OWNERDRAW | BS_NOTIFY, IDC_BTN_CHECKIN);
    makeControl(pageStatus_, L"?", WS_VISIBLE | BS_OWNERDRAW | BS_NOTIFY, IDC_BTN_ELEV_HELP);
    makeControl(pageStatus_, L"任意 Key", WS_VISIBLE | BS_OWNERDRAW | BS_NOTIFY, IDC_CHK_ANYKEY);
    setChecked(IDC_CHK_ANYKEY, cfg.allowAnyApiKey);
    makeControl(pageStatus_, L"", WS_VISIBLE | SS_LEFT, IDC_ST_KEYHINT);
    makeControl(pageStatus_, L"",
                WS_VISIBLE | ES_READONLY | ES_AUTOHSCROLL, IDC_ED_BASEURL);
    setControlText(GetDlgItem(pageStatus_, IDC_ED_BASEURL), baseUrlText().c_str());
    makeControl(pageStatus_, L"复制地址", WS_VISIBLE | BS_OWNERDRAW | BS_NOTIFY, IDC_BTN_COPYURL);
    makeControl(pageStatus_, L"",
                WS_VISIBLE | ES_AUTOHSCROLL, IDC_ED_APIKEY);
    setControlText(GetDlgItem(pageStatus_, IDC_ED_APIKEY), toWide(cfg.apiKey).c_str());
    makeControl(pageStatus_, L"复制密钥", WS_VISIBLE | BS_OWNERDRAW | BS_NOTIFY, IDC_BTN_COPY);
    makeControl(pageStatus_, L"重新生成", WS_VISIBLE | BS_OWNERDRAW | BS_NOTIFY, IDC_BTN_RESETKEY);
    updateApiKeyControls(pageStatus_, cfg.allowAnyApiKey);
    endpointTooltips_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
        CW_USEDEFAULT, CW_USEDEFAULT, hwnd_, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (endpointTooltips_) {
        SetWindowPos(endpointTooltips_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SendMessageW(endpointTooltips_, TTM_SETMAXTIPWIDTH, 0, s(hwnd_, 360));
        const auto addTip = [&](int id, const wchar_t* text) {
            TOOLINFOW tool{sizeof(tool)};
            tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
            tool.hwnd = pageStatus_;
            tool.uId = reinterpret_cast<UINT_PTR>(GetDlgItem(pageStatus_, id));
            tool.lpszText = const_cast<wchar_t*>(text);
            SendMessageW(endpointTooltips_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
        };
        addTip(IDC_BTN_COPYURL, L"复制地址");
        addTip(IDC_BTN_COPY, L"复制密钥");
        addTip(IDC_BTN_RESETKEY, L"重新生成密钥");
        addTip(IDC_ED_APIKEY, L"可自定义密钥，移开焦点后自动保存并生效");
        addTip(IDC_CHK_ANYKEY, L"开启后不校验请求密钥，可使用任意 Key 或不填写；关闭后校验已保存的密钥");
    }
    createModelControls();
}

void WindowController::showApiKeyHint(HWND hwnd, const std::wstring& text) {
    setControlText(GetDlgItem(pageStatus_, IDC_ST_KEYHINT), text.c_str());
    SetTimer(hwnd, kTimerApiKeyHint, 4000, nullptr);
}

bool WindowController::saveApiKeySettings(HWND hwnd, const std::string& key, bool allowAny) {
    if (applyingApiKey_) return false;
    applyingApiKey_ = true;
    struct SavingScope { bool& active; ~SavingScope() { active = false; } } saving{applyingApiKey_};
    auto& cfg = Config::instance();
    if (key == cfg.apiKey && allowAny == cfg.allowAnyApiKey) return true;
    const std::string previousKey = cfg.apiKey;
    const bool previousAny = cfg.allowAnyApiKey;
    cfg.apiKey = key;
    cfg.allowAnyApiKey = allowAny;
    std::string error;
    const bool saved = cfg.save(error);
    if (saved) settings::set(makeCoreSettings(cfg));
    else {
        cfg.apiKey = previousKey;
        cfg.allowAnyApiKey = previousAny;
    }
    setControlText(GetDlgItem(pageStatus_, IDC_ED_APIKEY), toWide(cfg.apiKey).c_str());
    setChecked(IDC_CHK_ANYKEY, cfg.allowAnyApiKey);
    InvalidateRect(GetDlgItem(pageStatus_, IDC_CHK_ANYKEY), nullptr, FALSE);
    updateApiKeyControls(pageStatus_, cfg.allowAnyApiKey);
    if (saved) {
        KillTimer(hwnd, kTimerApiKeyHint);
        setControlText(GetDlgItem(pageStatus_, IDC_ST_KEYHINT), L"");
    } else showApiKeyHint(hwnd, L"保存失败：" + toWide(error));
    return saved;
}

bool WindowController::applyApiKeyEdit(HWND hwnd) {
    if (!pageStatus_ || applyingApiKey_) return false;
    HWND edit = GetDlgItem(pageStatus_, IDC_ED_APIKEY);
    std::wstring value(GetWindowTextLengthW(edit) + 1, L'\0');
    GetWindowTextW(edit, value.data(), static_cast<int>(value.size()));
    value.resize(wcslen(value.c_str()));
    const auto first = value.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) {
        setControlText(edit, toWide(Config::instance().apiKey).c_str());
        showApiKeyHint(hwnd, L"密钥不能为空；不校验密钥请勾选“任意 Key”");
        return false;
    }
    value = value.substr(first, value.find_last_not_of(L" \t\r\n") - first + 1);
    const bool saved = saveApiKeySettings(hwnd, toUtf8(value), Config::instance().allowAnyApiKey);
    if (saved) setControlText(edit, value.c_str());
    return saved;
}

void WindowController::refreshStatusPage(HWND) {
    if (!pageStatus_) return;
    HWND urlEdit = GetDlgItem(pageStatus_, IDC_ED_BASEURL);
    if (urlEdit) setControlText(urlEdit, baseUrlText().c_str());
    auto accounts = AccountPool::instance().accounts();
    bool hasAccount = !accounts.empty();
    enableControl(GetDlgItem(pageStatus_, IDC_BTN_CREDITS), hasAccount);
    enableControl(GetDlgItem(pageStatus_, IDC_BTN_CHECKIN),
                 hasAccount && !checkinRunning_.load() && !credentials::busy());
    const wchar_t* checkinText = L"立即签到";
    const auto today = checkinLocalDay();
    if (hasAccount && accounts.front()->auth.isSaas()) {
        checkinText = L"企业用量";
    } else if (hasAccount) {
        int result=credentials::savedCheckinResult(accounts.front()->auth.credentialId,today);
        if(checkinAccount_.lock()==accounts.front() && checkinDay_==today) result=checkinResult_;
        if (checkinRunning_.load()) checkinText = L"签到中...";
        else if (result == 1) checkinText = L"今日已签到";
        else if (result == 0) checkinText = L"签到完成";
        else if (result == -2) checkinText = L"设备今日已签到";
        else if (result == -3) checkinText = L"到账待确认";
        else if (result < 0) checkinText = L"签到失败，重试";
    }
    setControlText(GetDlgItem(pageStatus_, IDC_BTN_CHECKIN), checkinText);
    // 比较账号卡真正显示的值；余额小数位、请求状态及跨日请求数均纳入。
    CardState current;
    if (hasAccount) {
        auto account = accounts.front();
        current.nickname = toWide(credentials::displayName(*account));
        current.state = account->queued.load() > 0 ? 4 : account->active.load() > 0 ? 2 : 3;
        double amount = account->credits.load();
        wchar_t amountText[64]{};
        if (amount >= 0) swprintf(amountText, 64, L"%.2f", amount);
        current.credits = amount >= 0 ? amountText : L"--";
        const auto today = stats::usageToday();
        current.creditsConsumed = formatCreditsConsumed(today.creditsConsumed);
        if (account->auth.isSaas()) {
            current.nickname += L" · 企业 SaaS";
            auto u = saas::usage(*account);
            current.credits = toWide(saas::summary(u));
            current.creditsConsumed = toWide(u.dump());
        }
        current.tokens = today.tokens;
    }
    bool changed = previousCardWindow_ != pageStatus_ || current != previousCard_;
    previousCard_ = std::move(current);
    previousCardWindow_ = pageStatus_;
    if (changed && activePage_ == PAGE_STATUS && !IsIconic(hwnd_)) {
        int width = logicalWidth(pageStatus_);
        // 账号卡外扩 8px 局部失效，不整页重绘
        R acct = accountCard(width);
        RECT card = physRect(pageStatus_, acct.x - 40, acct.y - 8, acct.w + 80, acct.h + 16);
        InvalidateRect(pageStatus_, &card, FALSE);
    }
}

} // namespace ui
