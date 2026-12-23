// CheckLogin.cpp - token 有效性校验（对应新版 TraeRelay 的 CheckLogin 校验）
// 逆向自 TraeRelay.exe (12-20)：POST /cloudide/api/v3/trae/CheckLogin
// 响应 Result.IsLogin=true 表示有效；错误码 20324/20101/20315/20125/20126/20401/20403 表示 token 失效。
#include "accounts/CheckLogin.h"
#include "common/Http.h"
#include "common/Json.h"
#include <stdexcept>

namespace checklogin {
namespace {
bool isDeadCode(const std::string& code) {
    static const char* DEAD[] = {
        "20324", "20101", "20315", "20125", "20126", "20401", "20403"
    };
    for (const char* c : DEAD) if (code == c) return true;
    return false;
}
}

bool verify(const std::string& accessToken, const std::string& userId, std::string& error) {
    http::Headers headers;
    headers.set("Content-Type", "application/json; charset=utf-8");
    headers.set("x-cloudide-token", accessToken);
    headers.set("Authorization", "Cloud-IDE-JWT " + accessToken);
    if (!userId.empty()) headers.set("x-uid", userId);
    headers.set("User-Agent", "Trae/1.0");

    // CheckLogin 无需请求体（与官方客户端一致）
    http::Response r = http::send("POST",
        "https://api.trae.cn/cloudide/api/v3/trae/CheckLogin", headers, "{}", 30000);
    if (!r.ok()) {
        error = "CheckLogin 请求失败，HTTP " + std::to_string(r.status);
        return false;
    }
    Json j;
    if (!Json::parse(r.body, j)) {
        error = "CheckLogin 响应格式错误";
        return false;
    }
    // 错误码：ResponseMetadata.Error.Code
    auto meta = j.get("ResponseMetadata", Json::object());
    auto err = meta.get("Error", Json::object());
    std::string code;
    auto cv = err.get("Code", Json());
    if (cv.isString()) code = cv.asString();
    else if (cv.isNumber()) code = std::to_string(cv.asInt());
    if (!code.empty() && code != "0") {
        if (isDeadCode(code)) {
            error = "该账号 token 已在服务端失效（被踢下线或已过期），请重新提取有效 token";
        } else {
            error = "CheckLogin 校验失败，错误码 " + code;
        }
        return false;
    }
    // 成功标志：Result.IsLogin
    auto result = j.get("Result", Json::object());
    auto isLogin = result.get("IsLogin", Json());
    if (isLogin.isBool()) return isLogin.asBool();
    if (isLogin.isNumber()) return isLogin.asInt() != 0;
    // 老版本可能直接在根级返回
    auto rootLogin = j.get("IsLogin", Json());
    if (rootLogin.isBool()) return rootLogin.asBool();
    error = "CheckLogin 响应缺少 IsLogin 字段";
    return false;
}
}
