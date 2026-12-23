// UserProfile.cpp - 账号头像与用户信息本地缓存
#include "accounts/UserProfile.h"
#include "accounts/Storage.h"
#include "common/Http.h"
#include "common/Log.h"
#include <filesystem>
#include <fstream>

namespace userprofile {
namespace {
std::string normHost(const std::string& host) {
    std::string h = host.empty() ? "https://api.trae.cn" : host;
    while (!h.empty() && h.back() == '/') h.pop_back();
    return h.rfind("http", 0) == 0 ? h : std::string("https://api.trae.cn");
}
bool writeFile(const std::filesystem::path& p, const std::string& data, bool binary) {
    std::ofstream f(p, binary ? (std::ios::binary | std::ios::trunc) : std::ios::trunc);
    if (!f.good()) return false;
    f.write(data.data(), (std::streamsize)data.size());
    return f.good();
}
} // namespace

// 关键：exeDir() 返回 UTF-8。所有路径一律用 UTF-8 字节串拼接并返回 UTF-8，
// 调用方统一用 u8path() 打开。绝不能用 path::string()（Windows 返回 GBK），
// 否则中文目录"用户头像"会被当 UTF-8 解读而乱码，文件打不开。
std::string cacheDir() {
    std::string dir = exeDir() + "\\用户头像";
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::u8path(dir), ec);
    return dir;
}
std::string avatarPath()   { return cacheDir() + "\\avatar.png"; }
std::string userInfoPath() { return cacheDir() + "\\UserInfo.json"; }

bool hasCachedAvatar() {
    std::error_code ec;
    auto p = std::filesystem::u8path(avatarPath());
    return std::filesystem::exists(p, ec) && std::filesystem::file_size(p, ec) > 0;
}

Json loadUserInfo() {
    Json j = Json::object();
    std::ifstream f(std::filesystem::u8path(userInfoPath()), std::ios::binary);
    if (!f.good()) return j;
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    Json::parse(text, j);
    return j;
}

std::string displayName() {
    Json j = loadUserInfo();
    Json res = j.get("Result", j);
    std::string name = res.get("ScreenName", Json("")).asString();
    if (name.empty()) name = res.get("Username", Json("")).asString();
    if (name.empty()) name = res.get("Name", Json("")).asString();
    return name;
}

namespace {
bool isImageBytes(const std::string& b) {
    const unsigned char* p = reinterpret_cast<const unsigned char*>(b.data());
    if (b.size() >= 8 && p[0] == 0x89 && b.compare(1, 3, "PNG") == 0) return true;
    if (b.size() >= 3 && p[0] == 0xFF && p[1] == 0xD8) return true;  // JPEG
    if (b.size() >= 6 && b.compare(0, 4, "GIF8") == 0) return true;  // GIF
    if (b.size() >= 12 && b.compare(0, 4, "RIFF") == 0 && b.compare(8, 4, "WEBP") == 0) return true;
    return false;
}
// 清空缓存：失败时兜底默认头像 + 空白用户名，避免残留旧资料被误读
void clearCache() {
    std::error_code ec;
    std::filesystem::remove(std::filesystem::u8path(avatarPath()), ec);
    std::filesystem::remove(std::filesystem::u8path(userInfoPath()), ec);
}
} // namespace

bool refreshProfile(const std::string& accessToken, const std::string& userId,
                    const std::string& host, std::string& error) {
    LOG_I("[资料] ========== 真实头像/用户名获取开始 ==========");

    // 已有本地缓存（头像 + 昵称）直接复用，零网络请求：避免每次启动重复下载，
    // 降低风控风险。缓存缺失或加载失败时才回源。
    if (hasCachedAvatar() && !displayName().empty()) {
        std::error_code ec;
        auto sz = std::filesystem::file_size(std::filesystem::u8path(avatarPath()), ec);
        LOG_I("[资料] 来源=本地缓存(零网络) 头像=[%s] 大小=%zu bytes 用户名=[%s]",
              avatarPath().c_str(), static_cast<size_t>(ec ? 0 : sz), displayName().c_str());
        LOG_I("[资料] ========== 复用缓存完成（未下载） ==========");
        return true;
    }
    LOG_I("[资料] 本地缓存不完整，准备回源 GetUserInfo");
    if (accessToken.empty()) {
        error = "缺少访问令牌，无法获取真实头像";
        LOG_W("[资料] 获取失败: %s", error.c_str());
        clearCache();
        return false;
    }

    // 1) 调 GetUserInfo（与登录时同一个接口），保存完整响应
    std::string api = normHost(host) + "/cloudide/api/v3/trae/GetUserInfo";
    LOG_I("[资料] 用户名来源=GetUserInfo 请求 POST %s (uid=%s)", api.c_str(), userId.c_str());
    http::Headers headers;
    headers.set("Content-Type", "application/json");
    headers.set("x-cloudide-token", accessToken);
    headers.set("Authorization", "Bearer " + accessToken);
    headers.set("x-uid", userId);
    Json body = Json::object();
    body.set("ReqSource", "IDE");
    body.set("IDEVersion", "3.4.30");
    auto r = http::send("POST", api, headers, body.dump(), 10000);
    if (!r.ok()) {
        error = "GetUserInfo 请求失败，HTTP " + std::to_string(r.status);
        LOG_W("[资料] 获取失败: %s", error.c_str());
        clearCache();
        return false;
    }

    Json full;
    if (!Json::parse(r.body, full)) {
        error = "GetUserInfo 响应解析失败";
        LOG_W("[资料] 获取失败: %s", error.c_str());
        clearCache();
        return false;
    }
    // 保存完整响应原文（GetUserInfo 的所有响应数据）
    if (!writeFile(std::filesystem::u8path(userInfoPath()), r.body, false)) {
        error = "UserInfo.json 写入失败";
        LOG_W("[资料] 获取失败: %s", error.c_str());
        clearCache();
        return false;
    }
    Json res = full.get("Result", full);
    std::string avatarUrl = res.get("AvatarUrl", Json("")).asString();
    std::string name = displayName();
    LOG_I("[资料] 用户名获取成功: [%s]（来源 UserInfo.json Result.ScreenName，已写入 %s）",
          name.c_str(), userInfoPath().c_str());
    if (avatarUrl.empty()) {
        error = "GetUserInfo 未返回 AvatarUrl";
        LOG_W("[资料] 获取失败: %s", error.c_str());
        clearCache();
        return false;
    }
    if (name.empty()) {
        error = "GetUserInfo 未返回有效昵称";
        LOG_W("[资料] 获取失败: %s", error.c_str());
        clearCache();
        return false;
    }

    // 2) 下载头像（标准 CDN 静态图片 GET），校验为真实图片字节
    LOG_I("[资料] 头像来源=远程CDN GET %s", avatarUrl.c_str());
    http::Headers imgHeaders;
    auto img = http::send("GET", avatarUrl, imgHeaders, "", 10000);
    if (!img.ok() || !isImageBytes(img.body)) {
        error = "头像下载失败，HTTP " + std::to_string(img.status);
        LOG_W("[资料] 获取失败: %s", error.c_str());
        clearCache();
        return false;
    }
    if (!writeFile(std::filesystem::u8path(avatarPath()), img.body, true)) {
        error = "头像写入失败";
        LOG_W("[资料] 获取失败: %s", error.c_str());
        clearCache();
        return false;
    }
    LOG_I("[资料] 头像获取成功: [%s] 大小=%zu bytes（圆形裁剪后显示，52x52）",
          avatarPath().c_str(), img.body.size());
    LOG_I("[资料] ========== 真实头像/用户名获取完成 ==========");
    return true;
}

bool ensureCached(const std::string& accessToken, const std::string& userId,
                  const std::string& host, std::string& error) {
    return refreshProfile(accessToken, userId, host, error);
}

} // namespace userprofile
