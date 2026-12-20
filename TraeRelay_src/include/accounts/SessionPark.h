// SessionPark.h - 切号时的会话快照/还原（对应新版 TraeRelay 的 sessions_parked.db）
#pragma once
#include <string>
#include <vector>

namespace sessionpark {
// 快照当前用户目录的会话库到按账号隔离的存档。
// 成功返回 true，error 输出失败原因。
bool snapshot(const std::string& userDir, const std::string& accountId, std::string& error);

// 把某账号的会话存档还原到用户目录（切号后调用）。
// 若该账号无存档，返回 false 且不改动（可配置继承上一账号）。
bool restore(const std::string& userDir, const std::string& accountId, std::string& error);

// 列出已有快照的账号 ID
std::vector<std::string> listSnapshots(const std::string& userDir);

// 存档目录（userDir\sessions_parked\<accountId>）
std::string snapshotDir(const std::string& userDir, const std::string& accountId);
}
