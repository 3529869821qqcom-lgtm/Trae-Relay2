// SessionPark.cpp - 切号会话快照/还原（逆向自 TraeRelay 新版切号流程第2/6步）
// 会话库位置：Trae 用户目录的 User\globalStorage\state.vscdb 及 workspaceStorage。
#include "accounts/SessionPark.h"
#include "common/Log.h"
#include <filesystem>
#include <fstream>
#include <system_error>
#include <cctype>

namespace fs = std::filesystem;

namespace sessionpark {
namespace {
// 会话库候选相对路径（相对 Trae User 目录）
const char* SESSION_FILES[] = {
    "globalStorage/state.vscdb",
    "globalStorage/state.vscdb.backup",
    "globalStorage/storage.json",
};
bool safeStem(const std::string& id) {
    if (id.empty()) return false;
    for (char c : id) {
        if (!(std::isalnum((unsigned char)c) || c == '_' || c == '-' || c == '@' || c == '.'))
            return false;
    }
    return true;
}
} // namespace

std::string snapshotDir(const std::string& userDir, const std::string& accountId) {
    std::string id = safeStem(accountId) ? accountId : "default";
    return (fs::path(userDir) / "sessions_parked" / id).string();
}

bool snapshot(const std::string& userDir, const std::string& accountId, std::string& error) {
    if (userDir.empty() || !fs::exists(userDir)) {
        error = "会话库目录不存在";
        return false;
    }
    fs::path dst(snapshotDir(userDir, accountId));
    std::error_code ec;
    fs::create_directories(dst, ec);
    if (ec) { error = "无法创建会话库目录"; return false; }

    int copied = 0;
    for (const char* rel : SESSION_FILES) {
        fs::path src = fs::path(userDir) / rel;
        if (!fs::exists(src, ec)) continue;
        fs::path target = dst / fs::path(rel).filename();
        fs::copy_file(src, target, fs::copy_options::overwrite_existing, ec);
        if (ec) { error = std::string("快照写入失败: ") + ec.message(); ec.clear(); continue; }
        ++copied;
    }
    // workspaceStorage 里的会话属于哪个工作区很难判定，整目录快照（体积可控）
    fs::path wsSrc = fs::path(userDir) / "workspaceStorage";
    if (fs::exists(wsSrc, ec)) {
        fs::path wsDst = dst / "workspaceStorage";
        fs::remove_all(wsDst, ec); ec.clear();
        fs::copy(wsSrc, wsDst, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        if (!ec) ++copied; else ec.clear();
    }
    if (copied == 0) { error = "会话库里没有可快照的文件"; return false; }
    LOG_I("会话快照 %s: %d 项", accountId.c_str(), copied);
    return true;
}

bool restore(const std::string& userDir, const std::string& accountId, std::string& error) {
    fs::path src(snapshotDir(userDir, accountId));
    std::error_code ec;
    if (!fs::exists(src, ec)) {
        error = "该账号没有会话快照";
        return false;
    }
    int restored = 0;
    for (const char* rel : SESSION_FILES) {
        fs::path f = src / fs::path(rel).filename();
        if (!fs::exists(f, ec)) continue;
        fs::path target = fs::path(userDir) / rel;
        fs::create_directories(target.parent_path(), ec); ec.clear();
        fs::copy_file(f, target, fs::copy_options::overwrite_existing, ec);
        if (ec) { error = std::string("会话还原失败: ") + ec.message(); ec.clear(); continue; }
        ++restored;
    }
    fs::path wsSrc = src / "workspaceStorage";
    if (fs::exists(wsSrc, ec)) {
        fs::path wsDst = fs::path(userDir) / "workspaceStorage";
        fs::remove_all(wsDst, ec); ec.clear();
        fs::copy(wsSrc, wsDst, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        if (!ec) ++restored; else ec.clear();
    }
    if (restored == 0) { error = "会话快照为空"; return false; }
    LOG_I("会话还原 %s: %d 项", accountId.c_str(), restored);
    return true;
}

std::vector<std::string> listSnapshots(const std::string& userDir) {
    std::vector<std::string> out;
    fs::path base = fs::path(userDir) / "sessions_parked";
    std::error_code ec;
    if (!fs::exists(base, ec)) return out;
    for (fs::directory_iterator it(base, ec), end; it != end; it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        if (it->is_directory(ec)) out.push_back(it->path().filename().string());
    }
    return out;
}
}
