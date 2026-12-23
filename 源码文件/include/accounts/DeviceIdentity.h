// DeviceIdentity.h - 切号时的设备身份重置（对应新版 TraeRelay 的 aha/devDeviceId override）
#pragma once
#include <string>
#include <vector>

namespace deviceid {
struct ResetResult {
    bool ok = false;
    std::string ahaId;        // 16 位 aha 设备 ID
    std::string machineId;
    std::string devDeviceId;
    int cacheFiles = 0;       // 清理的缓存文件数
    double cacheBytes = 0;    // 释放字节数
    std::string error;
};

// 为指定 Trae 用户目录重置设备身份：
// 1) 生成 16 位 aha 设备 ID
// 2) 写 aha-device-id.override.json / devDeviceId.override.json
// 3) 改 storage.json 的 telemetry.devDeviceId / machineId / sqmId
// 4) 补回 has_device_id_updated_to_aha = true
// 5) 清理 Service Worker / CacheStorage / ScriptCache 缓存
// 6) 校验写入结果
ResetResult reset(const std::string& userDir, const std::string& seed);

// 只清理缓存（不写设备 ID），返回 (成功数, 释放字节, 失败数)
std::vector<int> clearCache(const std::string& userDir);
}
