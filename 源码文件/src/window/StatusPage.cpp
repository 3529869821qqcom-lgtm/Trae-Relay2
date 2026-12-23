#include "window/WindowController.h"
#include "app/Config.h"
#include "common/Log.h"
#include "common/Stats.h"
#include "accounts/Saas.h"
#include "accounts/Storage.h"
#include "accounts/UserProfile.h"
#include <cmath>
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

// 宽匹配 patch：不再依赖精确字符串（旧写法把常量名 oe.MAIN_TO_SANDBOX_SEND_AUDIT_RESULT、
// 参数名 t、服务名 windowsMainService 全写死，TRAE 一升级改个变量名就匹配失败）。
// 新做法：定位 handleAuditResult 的函数体，用大括号配对找边界，只在函数体内删除
// 含 AUDIT_RESULT 的 sendToAll 调用（按括号配对定位整个调用），保留 logger.trace 与其余逻辑。
// 这样变量名、空格、枚举名、参数名怎么变都能命中。

// 在 [begin,end) 内找到第 openPos 个 '(' 对应的 ')'（跳过字符串字面量）
static size_t matchParen(const std::string& s, size_t openPos, size_t end) {
    if (openPos >= end || s[openPos] != '(') return std::string::npos;
    int depth = 0;
    bool inStr = false; char quote = 0; bool esc = false;
    for (size_t i = openPos; i < end; ++i) {
        char c = s[i];
        if (inStr) {
            if (esc) { esc = false; continue; }
            if (c == '\\') { esc = true; continue; }
            if (c == quote) inStr = false;
            continue;
        }
        if (c == '"' || c == '\'' || c == '`') { inStr = true; quote = c; continue; }
        if (c == '(') ++depth;
        else if (c == ')') { if (--depth == 0) return i; }
    }
    return std::string::npos;
}

// 判断一段调用参数里是否含 AUDIT_RESULT（大小写不敏感）
static bool callMentionsAudit(const std::string& s, size_t a, size_t b) {
    for (size_t i = a; i < b; ++i) {
        if (i + 12 <= b && _strnicmp(s.data() + i, "AUDIT_RESULT", 12) == 0) return true;
    }
    return false;
}

// 返回：0=已是patch状态, 1=本次刚patch成功, -1=失败/未找到
static int ensureTraeAuditPatch() {
    std::ifstream fin(TRAE_MAIN_JS, std::ios::binary);
    if (!fin.good()) return -1;
    std::string src((std::istreambuf_iterator<char>(fin)), std::istreambuf_iterator<char>());
    fin.close();
    if (src.find("[PATCHED") != std::string::npos) return 0; // 已 patch（宽松匹配，兼容旧标记 [PATCHED: ...]）

    // 逐个 handleAuditResult 定义尝试（文件里可能有分发 case 和定义两处，只改函数定义）
    const char* key = "handleAuditResult(";
    size_t from = 0;
    while (true) {
        size_t k = src.find(key, from);
        if (k == std::string::npos) break;
        from = k + strlen(key);
        // 确认是"函数定义"而非调用：匹配 (...) 后跳过空白必须是 '{'
        size_t closeParam = matchParen(src, k + strlen(key) - 1, src.size());
        if (closeParam == std::string::npos) continue;
        size_t brace = closeParam + 1;
        while (brace < src.size() && (src[brace] == ' ' || src[brace] == '\t' || src[brace] == '\n')) ++brace;
        if (brace >= src.size() || src[brace] != '{') continue; // 是调用，跳过
        // 函数体必须在合理距离内（防止跨越到下一个函数）
        if (brace > k + 200) continue;
        // 大括号配对找函数体结尾
        int d = 0; bool inStr = false; char quote = 0; bool esc = false; size_t bodyEnd = std::string::npos;
        for (size_t i = brace; i < src.size(); ++i) {
            char c = src[i];
            if (inStr) {
                if (esc) { esc = false; continue; }
                if (c == '\\') { esc = true; continue; }
                if (c == quote) inStr = false;
                continue;
            }
            if (c == '"' || c == '\'' || c == '`') { inStr = true; quote = c; continue; }
            if (c == '{') ++d;
            else if (c == '}') { if (--d == 0) { bodyEnd = i; break; } }
        }
        if (bodyEnd == std::string::npos) continue;

        // 在函数体内找 sendToAll( 调用
        size_t call = src.find("sendToAll(", brace);
        if (call == std::string::npos || call >= bodyEnd) continue;
        size_t open = call + strlen("sendToAll"); // 指向 '('
        size_t close = matchParen(src, open, bodyEnd);
        if (close == std::string::npos) continue;
        if (!callMentionsAudit(src, open, close)) continue;

        // 删除范围：从 sendToAll 前面的分隔符（逗号/分号）到 close
        size_t eraseFrom = call;
        while (eraseFrom > brace) {
            char prev = src[eraseFrom - 1];
            if (prev == ' ' || prev == '\t') --eraseFrom;
            else if (prev == ',' || prev == ';') { --eraseFrom; break; }
            else break;
        }
        // 备份原文件（仅一次）
        std::wstring bak = std::wstring(TRAE_MAIN_JS) + L".bak_before_auditpatch";
        if (!std::filesystem::exists(std::filesystem::path(bak))) {
            std::error_code ec;
            std::filesystem::copy_file(std::filesystem::path(TRAE_MAIN_JS), std::filesystem::path(bak), ec);
        }
        // 删掉广播调用
        src.replace(eraseFrom, close - eraseFrom + 1, "");
        // 在 handleAuditResult 的 trace 字符串里插 [PATCHED] 标记，供下次启动识别
        size_t trace = src.find("handleAuditResult", k);
        if (trace != std::string::npos && trace < brace + 400) {
            size_t q = src.find('"', trace);
            if (q != std::string::npos && q < brace + 400) src.insert(q + 1, "[PATCHED] ");
        }
        std::ofstream fout(TRAE_MAIN_JS, std::ios::binary | std::ios::trunc);
        if (!fout.good()) return -1;
        fout.write(src.data(), (std::streamsize)src.size());
        fout.close();
        return 1;
    }
    return -1; // 所有 handleAuditResult 都没找到含 AUDIT_RESULT 的 sendToAll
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

    // 升权状态徽章（页头右侧）：与右侧审核徽章同为双行等高，视觉对称
    {
        bool elevated = elevationActive();
        std::wstring title = elevated ? L"上帝模式已启用" : L"升权未启用";
        std::wstring sub   = elevated ? L"破甲提示词已注入请求" : L"未找到 system.md";
        const int bx = 160, by = 20, bw = 250, bh = 46;
        COLORREF bg   = elevated ? C_ACCENT_SOFT : C_ROW_STRIPE;
        COLORREF edge = elevated ? C_ACCENT : C_BORDER;
        COLORREF ink  = elevated ? C_ACCENT_INK : C_MUTED;
        dc.roundRect({ bx, by, bw, bh }, 13.0f, bg, edge, 1.0f);
        // 左侧状态圆点：绿色实心 + 中心高光，与右侧徽章一致
        dc.ellipse({ bx + 13, by + 14, 12, 12 }, ink);
        dc.ellipse({ bx + 16, by + 17, 6, 6 }, bg);
        drawText(dc, title, { bx + 33, by + 3, bw - 46, 21 }, FLabel,
                 ink, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        drawText(dc, sub, { bx + 33, by + 24, bw - 46, 18 }, FSmall,
                 C_MUTED, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
    }

    // TRAE 审核状态徽章：双行布局，主状态醒目 + 副说明灰色，宽匹配适配所有版本
    {
        static int patchState = -2; // -2=未检测, -1=失败, 0=已patch, 1=本次刚patch
        if (patchState == -2) patchState = ensureTraeAuditPatch();

        bool needRestart = false;
        std::wstring title, sub;
        if (patchState == -1) {
            title = L"结果审核未适配当前版本";
            sub   = L"未检测到可识别的审核代码，或 TRAE 未运行";
        } else {
            needRestart = auditNeedRestart();
            if (needRestart) {
                title = L"结果审核已去除 · 待重启生效";
                sub   = L"请重启 TRAE；输入审核无法去除，敏感内容请改用输入图片";
            } else {
                title = L"结果审核已去除";
                sub   = L"输入审核无法去除，敏感内容请改用输入图片";
            }
        }
        const int tipX = 490, tipY = 20, tipW = 400, tipH = 46;
        COLORREF bg   = needRestart ? C_ROW_STRIPE : C_ACCENT_SOFT;
        COLORREF edge = needRestart ? C_BORDER : C_ACCENT;
        COLORREF ink  = needRestart ? C_MUTED : C_ACCENT_INK;
        dc.roundRect({ tipX, tipY, tipW, tipH }, 13.0f, bg, edge, 1.0f);
        // 左侧状态圆点：绿色实心 + 中心高光，比文字里嵌 ● 更精致
        dc.ellipse({ tipX + 13, tipY + 14, 12, 12 }, ink);
        dc.ellipse({ tipX + 16, tipY + 17, 6, 6 }, bg);
        // 主标题加粗（FLabel 微软雅黑 semibold），副文案常规灰
        drawText(dc, title, { tipX + 33, tipY + 3, tipW - 46, 21 }, FLabel,
                 ink, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        drawText(dc, sub, { tipX + 33, tipY + 24, tipW - 46, 18 }, FSmall,
                 C_MUTED, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    }

    // —— 当前账号：状态 / 积分 / 今日 Token / 今日积分消耗 ——
    R acct = accountCard(width);
    paintPanel(dc, acct.x, acct.y, acct.w, acct.h);
    paintGroupLabel(dc, 160, 94, L"当前账号"); // 右移，避开奶龙挂件
    // "当前账号"右侧显示 TRAE 真实用户名（后台 GetUserInfo 同步成功后经
    // WM_APP_PROFILE_DONE 写入主线程内存缓存）。绘制路径零磁盘 IO、零网络；
    // 同步失败时 profileName_ 为空 → 兜底空白用户名，不显示。
    if (!profileName_.empty()) {
        // "当前账号"右侧留点间距；深色加粗，emoji 彩色，下面画一条绿色线
        const int ux = 232, uy = 90; // 用户名紧跟"当前账号"右侧
        dc.text(profileName_, { ux, uy, 400, 26 }, FEmoji, C_TEXT,
                { TextAlign::Left, TextVertical::Top });
        float tw = dc.textWidth(profileName_, FEmoji);
        dc.line({ float(ux), float(uy + 28) }, { float(ux) + tw, float(uy + 28) }, C_ACCENT, 1.5f);
    }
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
        // 账号头像：优先真实头像（后台下载的 avatar.png，路径已在主线程缓存），
        // 加载失败或为空时兜底 exe 内嵌默认头像（IDR_AVATAR_PNG=202）。
        // 绘制路径零磁盘 IO、零网络：drawImageFromFile 仅按 target+路径查内存位图缓存。
        constexpr int kAvatarResId = 202;
        int nameX = 60;
        try {
            // 奶龙挂件：20帧精灵图（5x4），每帧100ms，2秒循环。中心透明露出头像。
            // 挂件 110x110，中心对齐头像中心 (86,144) -> bounds (31,89,110,110)
            constexpr int kDragonSheetResId = 203;
            // 点击后3秒内播放，平时静止第0帧（省电）
            ULONGLONG now = GetTickCount64();
            bool animating = avatarTalkAt_ != 0 && (now - avatarTalkAt_) < 3000;
            int frame = animating ? static_cast<int>((now / 100) % 20) : 0;
            dc.drawSpriteFrame(kDragonSheetResId, frame, 5, 4, { 39, 89, 110, 110 });
            bool drewReal = !profileAvatarPath_.empty()
                && dc.drawImageFromFileCircle(profileAvatarPath_, { 68, 118, 52, 52 });
            if (!drewReal) dc.drawImageFromResource(kAvatarResId, { 68, 118, 52, 52 }); // 兜底默认头像
            nameX = 160; // 右移，避开奶龙挂件
        } catch (...) {
            nameX = 60; // 头像失败不影响名字位置
        }
        drawText(dc, nickname, { nameX, 126, width - nameX - 300, enterprise ? 30 : 38 }, FMetricSemibold, C_TEXT,
                 DT_LEFT | DT_SINGLELINE | DT_VCENTER);

        // 头像点击打字动画：逐字浮现 → 停留 → 淡出（总 4 秒）
        if (avatarTalkAt_ != 0) {
            static const wchar_t* kLines[] = {
                L"你好呀～点点我试试", L"今天也要开心哦！", L"别摸我的头啦～", L"一起加油吧！", L"嘿嘿，被你发现了",
                L"我在这里陪着你呢", L"点击我有惊喜哦～", L"奶龙上线，请多关照", L"今天也要元气满满", L"要不要休息一下？",
                L"你今天超棒的！", L"别熬夜啦早点睡", L"喝口水润润嗓子", L"代码写得真厉害", L"摸鱼时间到～",
                L"嗯嗯我在听呢", L"开心每一天呀", L"你是最棒的！", L"有问题尽管问我", L"嘿嘿嘿～",
                L"别戳我啦好痒", L"送你一朵小红花", L"今天运气不错哦", L"保持好心情～", L"你终于来啦！",
                L"想我没有呀～", L"我们一起冲鸭！", L"累了就歇会儿", L"加油加油！", L"你笑起来真好看",
                L"天气不错呢～", L"记得吃饭饭哦", L"别太累了知道吗", L"我在为你加油", L"今天也辛苦啦",
                L"嘻嘻，又被点到了", L"奶龙给你比心♥", L"万事顺意～", L"每天进步一点点", L"你一定可以的",
                L"放轻松，深呼吸", L"烦恼都走开～", L"好运正在路上", L"保持热爱呀", L"未来可期！",
                L"你今天真好看", L"要不要听个笑话", L"嘿嘿，开心吗", L"点点我继续聊", L"我在等你哦～",
                L"别着急慢慢来", L"一切都会好的", L"你超厉害的！", L"给你加个油～", L"今天也要微笑",
                L"风里雨里我等你", L"奶龙陪你加班", L"累了吧抱抱你", L"马上就好了哦", L"坚持就是胜利",
                L"你是最闪耀的星", L"梦想会实现的", L"别灰心嘛～", L"重新来一次吧", L"我相信你哦",
                L"嘿，精神一点！", L"太阳出来啦～", L"今天吃什么好呢", L"代码又崩了吗", L"别慌有我在",
                L"悄悄告诉你哦", L"这是个秘密～", L"嘿嘿被发现了", L"你点了好多次啦", L"我们交个朋友吧",
                L"奶龙最喜欢你了", L"今天也很感谢你", L"有你在真好～", L"一起努力吧！", L"明天会更精彩",
                L"记得抬头看看天", L"深呼吸一下下", L"烦恼抛到脑后", L"快乐会来的～", L"你值得更好的",
                L"好啦好啦我知道", L"别再戳我啦～", L"我有点害羞了", L"嘻嘻嘻～", L"今天就到这吧",
                L"下次再来找我玩", L"记得常来哦～", L"拜拜啦！", L"不走了吗？", L"我会想你的～",
                L"天天都有好心情", L"奶龙为你打气～", L"一起向前冲！", L"你是最棒的呀", L"快乐不请假～",

            };
            const std::wstring line = kLines[avatarTalkIndex_ % (sizeof(kLines) / sizeof(kLines[0]))];
            ULONGLONG elapsed = GetTickCount64() - avatarTalkAt_;
            if (elapsed >= 4000) {
                avatarTalkAt_ = 0; // 动画结束
            } else {
                const int total = static_cast<int>(line.size());
                int shown = 0;
                float alpha = 1.f;
                if (elapsed < 1200) {
                    shown = static_cast<int>(elapsed / 120); // 每字 120ms
                } else if (elapsed < 2800) {
                    shown = total;
                } else {
                    shown = total;
                    alpha = 1.f - static_cast<float>(elapsed - 2800) / 1200.f; // 淡出
                }
                if (shown > total) shown = total;
                if (shown > 0 && alpha > 0.f) {
                    std::wstring partial = line.substr(0, shown);
                    // 气泡宽度按完整台词固定，避免逐字浮现时宽度跳动
                    int tx = nameX + 320, ty = 120;
                    int tw = static_cast<int>(dc.textWidth(line, FBody)) + 32;
                    dc.roundRect({ tx, ty, tw, 44 }, 10.f, C_ACCENT_SOFT, C_ACCENT, 1.f);
                    dc.textAlpha(partial, { tx + 16, ty, tw - 32, 44 }, FBody, C_ACCENT, alpha,
                                 { TextAlign::Left, TextVertical::Center, false, false });
                }
            }
        }
        // 沿用四列间距，企业账号仅显示状态和今日 Token。
        const int columnWidth = (width - 120) / 4;
        const int valueWidth = columnWidth - 20;
        const int creditsX = 60 + columnWidth;
        const int tokensX = 60 + columnWidth * (enterprise ? 1 : 2);
        const int consumedX = 60 + columnWidth * 3;
        const auto today = stats::usageToday();
        // 小标题放大（FLabelLarge）
        dc.text(L"状态", { 60, 200, 120, 22 }, FLabelLarge, C_MUTED,
                { TextAlign::Left, TextVertical::Top });
        dc.text(L"今日 Token", { tokensX, 200, 220, 22 }, FLabelLarge, C_MUTED,
                { TextAlign::Left, TextVertical::Top });
        if (!enterprise) {
            dc.text(L"积分", { creditsX, 200, 120, 22 }, FLabelLarge, C_MUTED,
                    { TextAlign::Left, TextVertical::Top });
            dc.text(L"今日积分消耗", { consumedX, 200, 240, 22 }, FLabelLarge, C_MUTED,
                    { TextAlign::Left, TextVertical::Top });
        }
        const bool queued = account->queued.load() > 0;
        const bool active = account->active.load() > 0;
        const wchar_t* stateText = queued ? L"排队中" : active ? L"请求中" : L"正常";
        COLORREF stateColor = queued ? C_QUEUED : active ? C_REQUEST : C_ACCENT;
        dc.ellipse({ 62, 236, 8, 8 }, stateColor); // 固定圆点，不呼吸
        drawText(dc, stateText, { 78, 218, valueWidth - 18, 44 }, FBody, C_TEXT,
                 DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        if (!enterprise) {
            double amount = account->credits.load();
            std::wstring credits = L"--";
            if (amount >= 0) {
                wchar_t buf[64]{};
                swprintf(buf, 64, L"%.2f", amount);
                credits = buf;
            }
            drawText(dc, credits, { creditsX, 218, valueWidth, 44 }, FMetricLarge, C_TEXT,
                     DT_LEFT | DT_SINGLELINE | DT_VCENTER);
            drawText(dc, formatCreditsConsumed(today.creditsConsumed),
                     { consumedX, 218, valueWidth, 44 }, FMetricLarge, C_TEXT,
                     DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        }
        drawText(dc, formatTokens(today.tokens),
                 { tokensX, 218, valueWidth, 44 }, FMetricLarge, C_TEXT,
                 DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    }

    // —— 本地端点与密钥 ——
    R card = endpointCard(width);
    paintPanel(dc, card.x, card.y, card.w, card.h);
    paintGroupLabel(dc, 60, 300, L"本地端点");
    drawText(dc, L"端点", { 60, 326, 44, 32 }, FBody, C_MUTED,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    drawText(dc, L"密钥", { 60, 372, 44, 32 }, FBody, C_MUTED,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    paintField(dc, pageStatus_, IDC_ED_BASEURL);
    paintField(dc, pageStatus_, IDC_ED_APIKEY);
    paintModelSettings(dc, width);
}

void WindowController::layoutStatusPage() {
    int width = logicalWidth(pageStatus_);
    // 端点卡：字段外框来自几何源，控件按 EDIT 规则内缩、垂直居中
    placeField(pageStatus_, IDC_ED_BASEURL);
    place(pageStatus_, GetDlgItem(pageStatus_, IDC_BTN_COPYURL), { width - 92, 326, 32, 32 });
    placeField(pageStatus_, IDC_ED_APIKEY);
    place(pageStatus_, GetDlgItem(pageStatus_, IDC_BTN_COPY), { width - 224, 372, 32, 32 });
    place(pageStatus_, GetDlgItem(pageStatus_, IDC_BTN_RESETKEY), { width - 184, 372, 32, 32 });
    place(pageStatus_, GetDlgItem(pageStatus_, IDC_CHK_ANYKEY), { width - 140, 374, 80, 28 });
    place(pageStatus_, GetDlgItem(pageStatus_, IDC_ST_KEYHINT), { 160, 299, width - 370, 22 });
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
