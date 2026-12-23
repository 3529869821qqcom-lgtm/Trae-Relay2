// UserProfile.h - 账号头像与用户信息本地缓存
// 首次启动时调一次 GetUserInfo（复用登录接口），把完整响应存到
// exe 同目录"用户头像\UserInfo.json"，头像存到"用户头像\avatar.png"。
// 之后只要头像文件存在就直接用本地，不再请求网络。
#pragma once
#include <string>
#include "common/Json.h"

namespace userprofile {

// 缓存目录/文件路径（exe 同目录"用户头像"）
std::string cacheDir();
std::string avatarPath();
std::string userInfoPath();

// 头像文件是否已缓存（存在且非空）
bool hasCachedAvatar();

// 读取缓存的 UserInfo.json（完整 GetUserInfo 响应）；失败返回 object
Json loadUserInfo();

// 显示名：优先 UserInfo.json 的 ScreenName（真实昵称），无缓存返回空串
std::string displayName();

// 刷新真实资料：始终用账号 token 调一次 GetUserInfo，保存完整响应到
// UserInfo.json，下载 AvatarUrl 到 avatar.png。成功返回 true；
// 任一环节失败则清空本地缓存并返回 false，供 UI 兜底默认头像与空白用户名。
// 供启动时后台线程调用，不阻塞 UI。
bool refreshProfile(const std::string& accessToken, const std::string& userId,
                    const std::string& host, std::string& error);

// 兼容旧接口：等价于 refreshProfile（始终拉取真实资料，不再永久复用旧缓存）。
bool ensureCached(const std::string& accessToken, const std::string& userId,
                  const std::string& host, std::string& error);

} // namespace userprofile
