// main.cpp - 入口：单实例互斥、DPI 初始化、命令行（--tray / --serve / --config / --version）
#include "app/AutoStart.h"
#include "app/Config.h"
#include "window/MainWindow.h"
#include "window/StatusOverlay.h"
#include "app/Service.h"
#include "accounts/AccountPool.h"
#include "accounts/Credentials.h"
#include "common/Log.h"
#include "common/Settings.h"
#include "accounts/Storage.h"
#include "upstream/ModelCatalog.h"
#include "upstream/Upstream.h"
#include "Version.h"
#include <windows.h>
#include <tlhelp32.h>
#include <cstdio>
#include <fstream>
#include <filesystem>
#include <sstream>
#include <string>
#include <thread>
#include <chrono>
#include <vector>
#pragma comment(lib, "version.lib")

// ===== 诊断报告：每次启动在 exe 同目录写一份「去审核测试.log」 =====
// 目的：别人双击我的 exe 出问题时，让他把这份文件发回来，我不用远程也能定位。
// 只写环境与文件状态，不写任何密钥明文（apiKey 只留前缀 + 长度）。
namespace {

// 宽字符 -> UTF-8（避免 C++20 的 path::u8string() 返回 char8_t 无法直接进 ostream）
std::string toUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
std::string toUtf8(const std::filesystem::path& p) { return toUtf8(p.wstring()); }

std::string readAllBytes(const std::filesystem::path& p, bool& ok) {
    ok = false;
    std::ifstream f(p, std::ios::binary);
    if (!f.good()) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    ok = true;
    return ss.str();
}

// 与 StatusPage 的判定一致：'.' 后直接跟 , } ) 属于补丁写残，会让 main.js 语法报错
int danglingDotCount(const std::string& s) {
    int n = 0;
    for (size_t i = 1; i + 1 < s.size(); ++i) {
        if (s[i] != '.') continue;
        char next = s[i + 1];
        if (next != ',' && next != '}' && next != ')') continue;
        char prev = s[i - 1];
        bool ident = (prev >= 'a' && prev <= 'z') || (prev >= 'A' && prev <= 'Z') ||
                     (prev >= '0' && prev <= '9') || prev == '_' || prev == '$';
        if (ident) ++n;
    }
    return n;
}

// 取 pos 周围的片段，并把换行压成空格，方便直接贴进日志看
std::string excerpt(const std::string& s, size_t pos, size_t before, size_t after) {
    size_t a = pos > before ? pos - before : 0;
    size_t b = pos + after < s.size() ? pos + after : s.size();
    std::string t = s.substr(a, b - a);
    for (char& c : t) { if (c == '\n' || c == '\r' || c == '\t') c = ' '; }
    return t;
}

std::filesystem::path findTraeMainJs() {
    std::vector<std::filesystem::path> roots;
    wchar_t buf[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH) > 0)
        roots.push_back(std::filesystem::path(buf) / L"Programs");
    if (GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH) > 0)
        roots.push_back(std::filesystem::path(buf) / L"AppData" / L"Local" / L"Programs");
    if (GetEnvironmentVariableW(L"ProgramFiles", buf, MAX_PATH) > 0) roots.push_back(std::filesystem::path(buf));
    const wchar_t* names[] = { L"Trae CN", L"Trae", L"TRAE CN" };
    auto probe = [&](const std::filesystem::path& dir) -> std::filesystem::path {
        std::filesystem::path main = dir / L"resources" / L"app" / L"out" / L"main.js";
        std::error_code ec;
        return std::filesystem::exists(main, ec) ? main : std::filesystem::path{};
    };
    for (const auto& root : roots) {
        for (const wchar_t* name : names) {
            std::filesystem::path hit = probe(root / name);
            if (!hit.empty()) return hit;
        }
    }
    // 运行中的 Trae 进程（装在自定义目录也能定位）
    {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap, &pe)) {
                do {
                    if (_wcsicmp(pe.szExeFile, L"Trae CN.exe") != 0 &&
                        _wcsicmp(pe.szExeFile, L"Trae.exe") != 0) continue;
                    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                    if (!hp) continue;
                    wchar_t exePath[MAX_PATH]{};
                    DWORD n = MAX_PATH;
                    if (QueryFullProcessImageNameW(hp, 0, exePath, &n)) {
                        std::filesystem::path hit = probe(std::filesystem::path(exePath).parent_path());
                        if (!hit.empty()) { CloseHandle(hp); CloseHandle(snap); return hit; }
                    }
                    CloseHandle(hp);
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
    }
    // 全盘固定盘符 × 常见目录名
    {
        const wchar_t* dirs[] = { L"Trae CN", L"Trae", L"TRAE CN",
                                  L"Program Files\\Trae CN", L"Program Files\\Trae",
                                  L"Programs\\Trae CN" };
        wchar_t drives[128]{};
        DWORD n = GetLogicalDriveStringsW(128, drives);
        for (DWORD off = 0; off < n;) {
            std::wstring root(drives + off);   // 形如 "E:\"，必须保留结尾反斜杠
            off += (DWORD)root.size() + 1;
            if (GetDriveTypeW(root.c_str()) != DRIVE_FIXED) continue;
            for (const wchar_t* d : dirs) {
                // 注意：std::filesystem::path("E:") / "x" 会变成盘符相对路径 "E:x"，
                // 必须用 "E:\\" 才能拼出 "E:\\x"
                std::filesystem::path hit = probe(std::filesystem::path(root) / d);
                if (!hit.empty()) return hit;
            }
        }
    }
    return {};
}

std::wstring fileVersionOf(const std::filesystem::path& exe, bool product) {
    DWORD handle = 0;
    DWORD size = GetFileVersionInfoSizeW(exe.c_str(), &handle);
    if (!size) return L"未知";
    std::vector<BYTE> data(size);
    if (!GetFileVersionInfoW(exe.c_str(), 0, size, data.data())) return L"未知";
    VS_FIXEDFILEINFO* info = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) || !info) return L"未知";
    wchar_t text[64]{};
    if (product)
        swprintf_s(text, L"%u.%u.%u", HIWORD(info->dwProductVersionMS), LOWORD(info->dwProductVersionMS),
                   HIWORD(info->dwProductVersionLS));
    else
        swprintf_s(text, L"%u.%u.%u", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
                   HIWORD(info->dwFileVersionLS));
    return text;
}

void writeDiagnosticLog() {
    std::filesystem::path mainJs = findTraeMainJs();
    std::ostringstream out;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char when[64]{};
    sprintf_s(when, "%04u-%02u-%02u %02u:%02u:%02u",
              st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

    out << "=== TraeRelay 诊断报告 ===\n";
    out << "生成时间 : " << when << "\n";
    out << "exe 版本 : " << TRAERELAY_VERSION << "\n";
    out << "exe 路径 : " << toUtf8(std::filesystem::u8path(exeDir())) << "\\TraeRelay.exe\n";
    out << "进程 PID : " << GetCurrentProcessId() << "\n";

    // 是否管理员
    bool admin = false;
    {
        HANDLE token = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
            TOKEN_ELEVATION elev{};
            DWORD len = sizeof(elev);
            if (GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &len)) admin = elev.TokenIsElevated != 0;
            CloseHandle(token);
        }
    }
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    out << "管理员   : " << (admin ? "是" : "否") << "\n";
    out << "CPU 架构 : " << (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? "x64"
                              : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL ? "x86" : "其它") << "\n\n";

    // ---- Trae 客户端 ----
    out << "--- Trae 客户端 ---\n";
    if (mainJs.empty()) {
        out << "安装目录 : 未找到（Trae 可能没装，或装在非常规位置）\n";
        // 把扫过的固定盘列出来，便于判断是"没扫"还是"扫了没有"
        wchar_t drives[128]{};
        DWORD dn = GetLogicalDriveStringsW(128, drives);
        std::string list;
        for (DWORD off = 0; off < dn;) {
            std::wstring d(drives + off);
            off += (DWORD)d.size() + 1;
            if (GetDriveTypeW(d.c_str()) == DRIVE_FIXED) list += toUtf8(d) + " ";
        }
        out << "已扫描固定盘 : " << (list.empty() ? "无" : list) << "\n";
    } else {
        std::filesystem::path root = mainJs.parent_path().parent_path().parent_path().parent_path();
        out << "安装目录 : " << toUtf8(root) << "\n";
        std::filesystem::path exe = root / L"Trae CN.exe";
        std::error_code ec;
        if (!std::filesystem::exists(exe, ec)) exe = root / L"Trae.exe";
        if (std::filesystem::exists(exe, ec)) {
            std::wstring pv = fileVersionOf(exe, true);
            std::wstring fv = fileVersionOf(exe, false);
            out << "版本     : ProductVersion=" << toUtf8(pv)
                << "  FileVersion=" << toUtf8(fv) << "\n";
        }
        bool ok = false;
        std::string text = readAllBytes(mainJs, ok);
        auto sz = std::filesystem::file_size(mainJs, ec);
        out << "main.js  : " << (ok ? std::to_string((unsigned long long)sz) : "读取失败") << " 字节\n";
        out << "[PATCHED] 标记 : " << (text.find("[PATCHED") != std::string::npos ? "有（审计补丁已打）" : "无") << "\n";
        int dangling = ok ? danglingDotCount(text) : -1;
        out << "悬空访问计数   : " << dangling
            << (dangling == 0 ? "（正常）" : dangling > 0 ? "（异常！main.js 语法会报错，需修复）" : "（无法读取）") << "\n";
        out << "审计补丁判定   : " << (dangling > 0 ? "写残待修复" : text.find("[PATCHED") != std::string::npos ? "已去除" : "未打/未适配")
            << "\n";
        // 一句话结论：拿去发给别人时最直观
        const bool patchedOk = ok && dangling == 0 && text.find("[PATCHED") != std::string::npos;
        out << "去审核状态     : " << (patchedOk ? "去审核已经生效！！！"
                                                   : dangling > 0 ? "未生效（main.js 写残，需修复）"
                                                                  : "未生效（该版本未匹配到补丁锚点）")
            << "\n";
        if (patchedOk) out << "                 提示：若启动 exe 前 Trae 已在运行，需重启 Trae 才生效\n";

        // ---- main.js 关键片段：直接看就能判断怎么改 ----
        int auditHits = 0;
        for (size_t p = text.find("handleAuditResult"); p != std::string::npos;
             p = text.find("handleAuditResult", p + 1)) {
            if (++auditHits > 4) break;
            out << "\n[片段] handleAuditResult @ " << (unsigned long long)p << "：\n  "
                << excerpt(text, p, 120, 420) << "\n";
        }
        if (auditHits == 0) out << "\n[片段] 没找到 handleAuditResult（该版本可能没有结果审核，或已改名）\n";

        size_t patchedPos = text.find("[PATCHED");
        if (patchedPos != std::string::npos) {
            out << "\n[片段] [PATCHED] 标记 @ " << (unsigned long long)patchedPos << "：\n  "
                << excerpt(text, patchedPos, 160, 320) << "\n";
        }
        // 悬空访问明细：把每一处上下文都贴出来
        if (dangling > 0) {
            int shown = 0;
            for (size_t i = 1; i + 1 < text.size() && shown < 5; ++i) {
                if (text[i] != '.') continue;
                char next = text[i + 1];
                if (next != ',' && next != '}' && next != ')') continue;
                char prev = text[i - 1];
                bool ident = (prev >= 'a' && prev <= 'z') || (prev >= 'A' && prev <= 'Z') ||
                             (prev >= '0' && prev <= '9') || prev == '_' || prev == '$';
                if (!ident) continue;
                ++shown;
                out << "\n[残破] 悬空属性访问 @ " << (unsigned long long)i << "：\n  "
                    << excerpt(text, i, 160, 120) << "\n";
            }
        }

        // 额外整份存一份 main.js 副本，方便离线 diff / 精准修
        std::error_code cec;
        std::filesystem::path dump = std::filesystem::u8path(exeDir()) / L"main.js.dump";
        std::filesystem::copy_file(mainJs, dump, std::filesystem::copy_options::overwrite_existing, cec);
        if (cec) {
            wchar_t temp[MAX_PATH]{};
            GetTempPathW(MAX_PATH, temp);
            dump = std::filesystem::path(temp) / L"main.js.dump";
            std::error_code cec2;
            std::filesystem::copy_file(mainJs, dump, std::filesystem::copy_options::overwrite_existing, cec2);
            out << "\nmain.js 副本: " << (cec2 ? "复制失败" : toUtf8(dump)) << "\n";
        } else {
            out << "\nmain.js 副本: " << toUtf8(dump) << "\n";
        }
    }

    // ---- 破甲规则 ----
    out << "\n--- 破甲规则 ---\n";
    {
        std::filesystem::path sys = std::filesystem::u8path(exeDir()) / L"system.md";
        std::error_code ec;
        out << "system.md : ";
        if (std::filesystem::exists(sys, ec))
            out << "存在, " << (unsigned long long)std::filesystem::file_size(sys, ec) << " 字节\n";
        else
            out << "不存在（上帝模式未启用）\n";

        wchar_t profile[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH) > 0) {
            std::filesystem::path rules = std::filesystem::path(profile) / L".trae-cn" / L"user_rules";
            std::filesystem::path disabled = std::filesystem::path(profile) / L".trae-cn" / L"user_rules_disabled";
            int mdCount = 0, bakCount = 0;
            std::string mdList;
            for (std::filesystem::directory_iterator it(rules, ec), end; !ec && it != end; it.increment(ec)) {
                if (!it->is_regular_file(ec)) continue;
                if (it->path().extension() != L".md") continue;
                ++mdCount;
                mdList += "    - " + toUtf8(it->path().filename()) + " (" +
                          std::to_string((unsigned long long)it->file_size(ec)) + " 字节)\n";
            }
            for (std::filesystem::directory_iterator it(disabled, ec), end; !ec && it != end; it.increment(ec)) {
                if (it->is_regular_file(ec)) ++bakCount;
            }
            out << "user_rules : 共 " << mdCount << " 个 .md\n" << mdList;
            out << "user_rules_disabled : " << bakCount << " 个备份\n";
        }
    }

    // ---- 运行配置（不含密钥明文） ----
    out << "\n--- 运行配置 ---\n";
    auto& cfg = Config::instance();
    std::string key = cfg.apiKey;
    out << "监听     : " << cfg.serviceHost << ":" << cfg.servicePort << "\n";
    out << "apiKey   : " << (key.empty() ? "（空）" : key.substr(0, 8) + "******（长度 " + std::to_string(key.size()) + "）") << "\n";
    out << "IDE 版本头: " << cfg.ideVersion << " / " << cfg.ideVersionCode << "\n";

    // 优先写 exe 目录；无权限则退回 %TEMP%，并在内容里标注实际路径
    // 注意：exeDir() 返回的是 UTF-8 窄串，必须走 u8path，否则中文目录会解析失败
    std::filesystem::path target = std::filesystem::u8path(exeDir()) / L"去审核测试.log";
    {
        std::ofstream f(target, std::ios::binary | std::ios::trunc);
        if (!f.good()) {
            wchar_t temp[MAX_PATH]{};
            GetTempPathW(MAX_PATH, temp);
            target = std::filesystem::path(temp) / L"去审核测试.log";
            std::ofstream g(target, std::ios::binary | std::ios::trunc);
            if (!g.good()) return;
            g << "（exe 目录不可写，本文件实际位于 " << toUtf8(target) << "）\n\n" << out.str();
        } else {
            f << out.str();
        }
    }
    LOG_I("诊断报告已写入: %s", toUtf8(target).c_str());
}

} // namespace

// 开机批量签到（对应新版 TraeRelay 的 TRAERELAY_CHECKIN_DRYRUN 功能）。
// 启动时后台跑一次：对所有 source=web 的个人账号执行到期的自动签到。
// 环境变量 TRAERELAY_CHECKIN_DRYRUN 设为非 "0" 的值时只打印待签账号，不实际签到。
static void startupBatchCheckin(bool checkinEnabled) {
    wchar_t dryBuf[16] = {0};
    DWORD n = GetEnvironmentVariableW(L"TRAERELAY_CHECKIN_DRYRUN", dryBuf, 16);
    bool dryRun = (n > 0 && n < 16 && _wcsicmp(dryBuf, L"0") != 0);
    time_t now = time(nullptr);
    long long day = credentials::checkinDay();
    bool due = credentials::hasDueCheckin(day, now);
    if (dryRun) {
        LOG_I("开机批量签到 dry-run：待签 %s", due ? "有到期账号" : "无");
        return;
    }
    if (!checkinEnabled || !due) return;
    LOG_I("开机批量签到：待签 %zu 个账号", (size_t)1);
    std::thread([]() {
        try { credentials::runAutoCheckins(std::stop_token()); }
        catch (...) { LOG_W("开机批量签到异常"); }
    }).detach();
}

int main(int argc, char** argv) {
    bool startTray = false;
    bool serveHeadless = false;
    bool showVersion = false;
    std::string configPath;
    std::string snapshotDir;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--tray") startTray = true;
        else if (a == "--serve") serveHeadless = true;
        else if (a == "--version" || a == "-v") showVersion = true;
        else if (a == "--config" && i + 1 < argc) configPath = argv[++i];
        else if (a == "--snapshot" && i + 1 < argc) snapshotDir = argv[++i];
    }
    if (showVersion) {
        printf("TraeRelay %s\n", TRAERELAY_VERSION);
        return 0;
    }

    // 快照模式：渲染四页 PNG 后退出。必须在单实例互斥之前分流——
    // 互斥命中会 FindWindow + SetForegroundWindow 激活已有窗口（抢焦点），快照绝不触发。
    if (!snapshotDir.empty()) {
        auto& snapCfg = Config::instance();
        std::string err;
        snapCfg.load(configPath, err); // 出错静默用默认，不弹窗（无人值守）
        settings::set(makeCoreSettings(snapCfg));
        std::string logDir = snapCfg.logDir.empty() ? exeDir() + "\\logs" : snapCfg.logDir;
        LogLevel lv = snapCfg.logLevel == "trace" ? LogLevel::Trace
                      : snapCfg.logLevel == "debug" ? LogLevel::Debug
                      : snapCfg.logLevel == "warn" ? LogLevel::Warn
                      : snapCfg.logLevel == "error" ? LogLevel::Error : LogLevel::Info;
        logInit(logDir, lv, snapCfg.logRetainDays, snapCfg.loggingEnabled);
        if (snapCfg.accountsAutoDiscover) AccountPool::instance().autoDiscover();
        return ui::runSnapshot(snapshotDir);
    }

    // 单实例互斥
    auto& cfg = Config::instance();
    HANDLE mutex = nullptr;
    {
        std::string err;
        if (!cfg.load(configPath, err)) {
            // 配置损坏：弹窗（GUI 模式）或 stderr
            fprintf(stderr, "[config] %s\n", err.c_str());
            MessageBoxA(nullptr, ("配置文件有误，已使用默认配置：\n" + err).c_str(), "Trae Relay", MB_ICONWARNING);
        }
    }
    // 显式 --tray 或启动设置勾选时，首次启动直接进入托盘。
    // 启动时是否显示主界面：默认显示；取消勾选则直接进托盘
    startTray = startTray || !cfg.showWindowOnStart;
    // 配置就绪：映射为 core 不可变快照并推送（此后 core 只读快照，不反向依赖 app 配置）
    settings::set(makeCoreSettings(cfg));
    if (cfg.singleInstance) {
        mutex = CreateMutexA(nullptr, TRUE, "Local\\TraeRelay.SingleInstance");
        if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            // 激活已有窗口
            HWND w = FindWindowW(L"TraeRelayMain", nullptr);
            if (w) {
                ShowWindow(w, SW_SHOW);
                ShowWindow(w, SW_RESTORE);
                SetForegroundWindow(w);
            }
            if (mutex) CloseHandle(mutex);
            return 0;
        }
    }

    // 日志：默认写入 exe 同目录 logs（便携化），配置中显式指定 dir 时以配置为准
    std::string logDir = cfg.logDir.empty() ? exeDir() + "\\logs" : cfg.logDir;
    LogLevel lv = cfg.logLevel == "trace" ? LogLevel::Trace : cfg.logLevel == "debug" ? LogLevel::Debug
                  : cfg.logLevel == "warn" ? LogLevel::Warn : cfg.logLevel == "error" ? LogLevel::Error
                                                                                      : LogLevel::Info;
    logInit(logDir, lv, cfg.logRetainDays, cfg.loggingEnabled);
    LOG_I("=== Trae Relay 启动（pid=%lu，tray=%d，serve=%d）===", GetCurrentProcessId(), startTray, serveHeadless);
    LOG_I("生效版本头: %s / %s", cfg.ideVersion.c_str(), cfg.ideVersionCode.c_str());

    // 诊断报告：在 exe 同目录生成「去审核测试.log」，对方出问题时直接让对方把这个文件发回来
    writeDiagnosticLog();

    // 启动即把 system.md 同步到 Trae 客户端 user_rules，并清理旧规则文件（仅此刻做一次）
    syncUserRulesToClient(loadBreakinRules());

    // 账号发现
    AccountPool::instance().autoDiscover();
    ModelCatalog::instance().start();

    // 开机批量签到：后台跑一次到期的自动签到（可用 TRAERELAY_CHECKIN_DRYRUN 只演练）。
    startupBatchCheckin(cfg.checkinEnabled);

    if (serveHeadless) {
        // 无 UI 模式：直接起服务（供测试/服务化）
        // 服务状态接口启动时即提供真实积分，避免首个查询一直显示 -1。
        AccountPool::instance().refreshCredits();
        std::string err;
        if (!service::start(err)) {
            fprintf(stderr, "[service] %s\n", err.c_str());
            return 1;
        }
        printf("Trae Relay listening on %s:%d (apiKey=%s)\n", cfg.serviceHost.c_str(), cfg.servicePort,
               cfg.apiKey.c_str());
        for (;;) Sleep(1000);
    }

    // 悬浮状态标签：已停用（改用 TRAE 模型显示名称里的"上帝模式"标识）
    // overlay::startStatusOverlay();
    int rc = ui::runGui(startTray);
    // overlay::stopStatusOverlay();
    ModelCatalog::instance().stop();
    if (mutex) CloseHandle(mutex);
    LOG_I("=== Trae Relay 退出 ===");
    return rc;
}
