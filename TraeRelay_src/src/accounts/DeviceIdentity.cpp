// DeviceIdentity.cpp - 设备身份重置（逆向自 TraeRelay 新版 FUN_140025c70）
// 切号时为本账号生成专属设备身份，避免多账号共用设备触发服务端风控/9074。
#include "accounts/DeviceIdentity.h"
#include "accounts/Storage.h"
#include "common/Json.h"
#include "common/Log.h"
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <random>
#include <chrono>
#include <cctype>

namespace fs = std::filesystem;

namespace deviceid {
namespace {
std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss; ss << f.rdbuf();
    return ss.str();
}
bool writeFile(const fs::path& p, const std::string& data) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(data.data(), (std::streamsize)data.size());
    f.flush();
    return f.good();
}
// 16 位数字设备 ID（首位非 0）
std::string gen16(const std::string& seed) {
    std::mt19937_64 rng(std::chrono::steady_clock::now().time_since_epoch().count()
                        + std::hash<std::string>{}(seed));
    std::uniform_int_distribution<unsigned long long> d(1000000000000000ULL, 9999999999999999ULL);
    return std::to_string(d(rng));
}
// 递归统计并删除缓存目录下的文件
void clearDir(const fs::path& dir, int& files, double& bytes, int& failed) {
    std::error_code ec;
    if (!fs::exists(dir, ec)) return;
    for (fs::recursive_directory_iterator it(dir, ec), end; it != end; it.increment(ec)) {
        if (ec) { ++failed; ec.clear(); continue; }
        if (!it->is_regular_file(ec)) continue;
        std::uintmax_t sz = 0;
        try { sz = it->file_size(ec); } catch (...) {}
        if (!ec) { bytes += (double)sz; ++files; }
        std::error_code rem;
        fs::remove(it->path(), rem);
        if (rem) ++failed;
    }
}
} // namespace

std::vector<int> clearCache(const std::string& userDir) {
    int files = 0, failed = 0;
    double bytes = 0;
    fs::path base(userDir);
    // 新版 Trae 的缓存位置
    clearDir(base / "Service Worker" / "CacheStorage", files, bytes, failed);
    clearDir(base / "Service Worker" / "ScriptCache", files, bytes, failed);
    clearDir(base / "CachedConfigurations", files, bytes, failed);
    clearDir(base / "CachedExtensionVSIXs", files, bytes, failed);
    clearDir(base / "CachedProfilesData", files, bytes, failed);
    LOG_I("缓存清理: 成功 %d 个，失败 %d 个，释放 %.1f MB", files, failed, bytes / 1048576.0);
    return { files, (int)bytes, failed };
}

ResetResult reset(const std::string& userDir, const std::string& seed) {
    ResetResult r;
    if (userDir.empty() || !fs::exists(userDir)) {
        r.error = "未找到 Trae 用户数据目录，请确认 Trae 已安装";
        return r;
    }
    fs::path base(userDir);
    fs::path storage = base / "globalStorage" / "storage.json";

    r.ahaId = gen16("aha:" + seed);
    r.machineId = gen16("machine:" + seed);
    r.devDeviceId = gen16("dev:" + seed);

    // 1) override 文件（新版的双写策略）
    Json ov = Json::object();
    ov.set("device_id", Json(r.ahaId));
    ov.set("deviceId", Json(r.ahaId));
    ov.set("has_device_id_updated_to_aha", Json(true));
    if (!writeFile(base / "aha-device-id.override.json", ov.dump())) {
        r.error = "aha设备ID 写入失败";
        return r;
    }
    Json ov2 = Json::object();
    ov2.set("devDeviceId", Json(r.devDeviceId));
    if (!writeFile(base / "devDeviceId.override.json", ov2.dump())) {
        r.error = "devDeviceId覆盖 写入失败";
        return r;
    }

    // 2) 改 storage.json 的 telemetry.*（保留其他键）
    if (fs::exists(storage)) {
        std::string text = readFile(storage);
        Json j;
        if (Json::parse(text, j) && j.isObject()) {
            j.set("telemetry.machineId", Json(r.machineId));
            j.set("telemetry.devDeviceId", Json(r.devDeviceId));
            j.set("has_device_id_updated_to_aha", Json(true));
            if (!writeFile(storage, j.dump(true))) {
                r.error = "storage.json 写入失败";
                return r;
            }
        } else {
            r.error = "storage.json 解析失败";
            return r;
        }
    }

    // 3) 清缓存
    int files = 0, failed = 0;
    double bytes = 0;
    clearDir(base / "Service Worker" / "CacheStorage", files, bytes, failed);
    clearDir(base / "Service Worker" / "ScriptCache", files, bytes, failed);
    r.cacheFiles = files;
    r.cacheBytes = bytes;

    // 4) 校验：override 文件必须存在且可读
    if (readFile(base / "aha-device-id.override.json").empty() ||
        readFile(base / "devDeviceId.override.json").empty()) {
        r.error = "重置设备身份不到位（缓存/设备ID/旧凭证未全部清除），请重试";
        return r;
    }
    r.ok = true;
    return r;
}
}
