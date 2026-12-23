// CheckLogin.h - 导入/切号前的 token 有效性校验（不消耗 refreshToken）
#pragma once
#include <string>

namespace checklogin {
// 校验 accessToken 是否仍然有效。
// 返回 true = 有效；false = 失效（token 被踢下线/过期）。
// error 输出失败原因，供 UI 提示。
bool verify(const std::string& accessToken, const std::string& userId, std::string& error);
}
