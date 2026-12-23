// ModelCatalog.cpp - 模型配置表缓存（get_detail_param 主目录）
#include "upstream/ModelCatalog.h"
#include "accounts/AccountPool.h"
#include "accounts/Credentials.h"
#include "accounts/Storage.h"
#include "common/Log.h"
#include "common/Settings.h"
#include "upstream/Upstream.h"
#include <algorithm>
#include <cctype>
#include <ctime>
#include <thread>

static std::string jstr(const Json& j, std::initializer_list<const char*> keys, const std::string& def = "") {
    for (auto k : keys) {
        const Json* v = j.find(k);
        if (v && v->isString()) return v->asString();
        if (v && v->isNumber()) return std::to_string((long long)v->asDouble());
    }
    return def;
}
static long long jint(const Json& j, std::initializer_list<const char*> keys, long long def) {
    for (auto k : keys) {
        const Json* v = j.find(k);
        if (v && v->isNumber()) return v->asInt(def);
        if (v && v->isString()) {
            char* e = nullptr;
            long long r = _strtoi64(v->asString().c_str(), &e, 10);
            if (e && *e == '\0' && e != v->asString().c_str()) return r;
        }
    }
    return def;
}

static std::string normalizeEffort(std::string value) {
    for (auto& c : value) c = (char)tolower((unsigned char)c);
    size_t a = value.find_first_not_of(" \t");
    size_t b = value.find_last_not_of(" \t");
    if (a == std::string::npos) return {};
    value = value.substr(a, b - a + 1);
    // 模型目录值直接使用 Trae 原生档位。
    return value;
}

static bool isInternalModelName(const std::string& name) {
    std::string lower = name;
    for (auto& c : lower) c = (char)tolower((unsigned char)c);
    // custom_* 是用户自定义连接，不属于 Trae 内置模型目录。
    if (lower.rfind("custom_", 0) == 0) return true;
    // Agent/Code 目录还会返回自动代理、搜索代理和内部审查节点；这些
    // 不是用户可选的主模型，不能混进 /v1/models。
    if (lower.rfind("search_agent", 0) == 0 ||
        lower.rfind("browser_use", 0) == 0 ||
        lower.rfind("computer_use", 0) == 0 ||
        lower.rfind("file_search", 0) == 0 ||
        lower.rfind("explore_", 0) == 0 ||
        lower.size() > 5 && lower.compare(lower.size() - 5, 5, "-auto") == 0)
        return true;
    if (lower == "doubao-for-auto" || lower == "glm-4.7" ||
        lower == "glm-4.6" || lower == "minimax-m2" ||
        lower == "minimax-m2.1" || lower == "kimi-k2-0905") return true;
    for (auto& suffix : { std::string("summary"), std::string("fast_apply"),
                          std::string("fast_apply_new"), std::string("title_generation"),
                          std::string("input_optimization"), std::string("context_selection") }) {
        if (lower == suffix) return true;
    }
    return false;
}

static bool jsonBool(const Json& j, const char* key, bool def = false) {
    const Json* v = j.find(key);
    return v && v->isBool() ? v->asBool(def) : def;
}

// 视觉能力探测。Trae 目录没有稳定公开的字段名，这里只认明确信号：
// support_vision / vision_enabled / multimodal 等布尔键，或能力数组里出现
// vision / image。任何明确信号都没有时，调用方按 true 透传（上游不支持会
// 明确报错），避免把支持图片的模型误判成纯文本。
static void detectVision(const Json& m, bool& sawSignal, bool& vision) {
    static const char* kBoolKeys[] = {
        "support_vision", "vision_support", "vision_enabled", "support_image",
        "support_image_input", "image_input_enabled", "multimodal", "is_multimodal",
        "support_multimodal", "vision"
    };
    if (m.isObject()) {
        for (auto k : kBoolKeys) {
            const Json* v = m.find(k);
            if (!v) continue;
            sawSignal = true;
            if (v->isBool()) vision = vision || v->asBool();
            else if (v->isString()) {
                std::string s = v->asString();
                for (auto& ch : s) ch = (char)tolower((unsigned char)ch);
                vision = vision || s == "true" || s == "1" || s == "yes";
            }
        }
        // capabilities / modalities / tags 等数组里出现 vision / image / multimodal
        static const char* kArrKeys[] = { "capabilities", "modalities", "tags", "features_list" };
        for (auto k : kArrKeys) {
            const Json* a = m.find(k);
            if (!a || !a->isArray()) continue;
            for (size_t i = 0; i < a->size(); ++i) {
                if (!a->at(i).isString()) continue;
                std::string s = a->at(i).asString();
                for (auto& ch : s) ch = (char)tolower((unsigned char)ch);
                if (s.find("vision") != std::string::npos || s.find("image") != std::string::npos ||
                    s.find("multimodal") != std::string::npos) {
                    sawSignal = true;
                    vision = true;
                }
            }
        }
    }
}

static void capsFromModelJson(const Json& m, ModelCaps& c) {
    c.configName = jstr(m, { "config_name", "name", "configName" }, c.configName);
    c.modelName = jstr(m, { "model_name", "modelName", "raw_model_name" }, c.modelName.empty() ? c.configName : c.modelName);
    c.displayName = jstr(m, { "display_model_name", "display_name", "displayName" },
                          c.displayName.empty() ? c.configName : c.displayName);
    c.configSource = (int)jint(m, { "config_source", "configSource" }, c.configSource);
    c.provider = jstr(m, { "provider" }, c.provider);
    c.isPreset = m.get("is_preset", Json(true)).asBool(true);
    const Json* mm = m.find("max_mode");
    if (mm) c.maxMode = mm->asBool();
    mm = m.find("is_dollar_max");
    if (mm && mm->isBool()) c.maxMode = c.maxMode || mm->asBool();
    // display_config 内的 max_mode / display_name
    const Json* dc = m.find("display_config");
    if (dc && dc->isObject()) {
        const Json* dmm = dc->find("max_mode");
        if (dmm && dmm->isBool() && dmm->asBool()) c.maxMode = true;
        const Json* dn = dc->find("display_name");
        if (dn && dn->isString() && (c.displayName.empty() || c.displayName == c.configName))
            c.displayName = dn->asString();
    }
    // 计费倍率：display_contact_config 是 JSON 字符串，完整结构（2026-09-19 实测）：
    //   consumption_rate.data.rate = 基础倍率
    //   discount{subKey:"member_discount", data:{original_consumption_rate,
    //     consumption_rate(会员全天价), member_discount(折扣百分比), is_discount_matched}}
    //   activity_discount{subKey, data:{current{discount_type, before_consumption_rate,
    //     consumption_rate(活动价), discount}, member{after_consumption_rate(活动会员全天价)},
    //     off_peak{..., time_windows:[{weekdays[1..7], start_minute, end_minute}]（北京时间）}}}
    // 显示/计费按会员身份 + 时间窗门控（见 modelRateView），这里只做忠实解析。
    const Json* dcc = m.find("display_contact_config");
    if (dcc && dcc->isString() && !dcc->asString().empty()) {
        Json dccObj;
        if (Json::parse(dcc->asString(), dccObj) && dccObj.isObject()) {
            auto num = [](const Json* v) -> double {
                return v && v->isNumber() && v->asDouble() > 0 ? v->asDouble() : 0;
            };
            const Json* crObj = dccObj.find("consumption_rate");
            double rb = 0;
            if (crObj && crObj->isObject()) {
                const Json* cd = crObj->find("data");
                if (!cd || !cd->isObject()) cd = crObj;
                rb = num(cd->find("rate"));
            }
            if (rb > 0) c.rateBase = rb;
            const Json* dis = dccObj.find("discount");
            if (dis && dis->isObject()) {
                const Json* dd = dis->find("data");
                if (dd && dd->isObject()) {
                    double rm = num(dd->find("consumption_rate"));
                    if (rm > 0) {
                        c.rateMember = rm;
                        c.memberDiscountOff = (int)dd->get("member_discount", Json((double)0)).asDouble(0);
                    }
                }
            }
            // 限时免费：activity_free.enable=true（如 Kuka-T），rate 通常为 0
            const Json* af = dccObj.find("activity_free");
            if (af && af->isObject()) {
                const Json* afEnable = af->find("enable");
                if (afEnable && afEnable->isBool() && afEnable->asBool()) {
                    c.activityIsFree = true;
                    c.activityType = "free";
                    c.rateActivity = 0;
                    const Json* afData = af->find("data");
                    if (afData && afData->isObject())
                        c.activityId = afData->get("activity_id", Json("")).asString();
                }
            }
            const Json* ad = dccObj.find("activity_discount");
            if (ad && ad->isObject()) {
                const Json* add = ad->find("data");
                if (add && add->isObject()) {
                    const Json* cur = add->find("current");
                    if (cur && cur->isObject()) {
                        double r = num(cur->find("consumption_rate"));
                        // 限时免费：consumption_rate = 0，也要记录活动类型（否则标签丢失）
                        const Json* rateField = cur->find("consumption_rate");
                        bool hasRate = rateField && !rateField->isNull();
                        if (hasRate && r >= 0) {
                            c.rateActivity = r;
                            c.activityIsFree = (r == 0);
                            std::string dt = cur->get("discount_type", Json("")).asString();
                            if (!dt.empty()) c.activityType = dt;
                        }
                        // 活动模型目录 rate 字段是折后现价，真原价在 before（2026-09-19 实测：
                        // evolving 限时 0.8→0.08 / turbo 补贴 0.4→0.2 / deepseek 闲时 0.16→0.08）
                        double b = num(cur->find("before_consumption_rate"));
                        if (b > 0) c.rateActivityBefore = b;
                    }
                    const Json* mem = add->find("member");
                    if (mem && mem->isObject()) {
                        double r = num(mem->find("after_consumption_rate"));
                        if (r > 0) c.rateActivityMember = r;
                    }
                    const Json* op = add->find("off_peak");
                    if (op && op->isObject()) {
                        const Json* tw = op->find("time_windows");
                        if (tw && tw->isArray()) {
                            for (size_t i = 0; i < tw->size(); ++i) {
                                const Json& w = tw->at(i);
                                if (!w.isObject()) continue;
                                ModelCaps::OffPeakWindow win;
                                win.startMinute = (int)w.get("start_minute", Json((double)0)).asDouble(0);
                                win.endMinute = (int)w.get("end_minute", Json((double)0)).asDouble(0);
                                const Json* wd = w.find("weekdays");
                                if (wd && wd->isArray())
                                    for (size_t k = 0; k < wd->size(); ++k)
                                        win.weekdays.push_back((int)wd->at(k).asDouble(0));
                                if (win.endMinute > win.startMinute) c.offPeakWindows.push_back(win);
                            }
                        }
                    }
                }
            }
        }
    }
    const Json* cws = m.find("context_window_size");
    if (cws && cws->isObject()) {
        c.cwDefault = jint(*cws, { "default" }, c.cwDefault);
        const Json* mx = cws->find("max");
        if (mx && mx->isArray()) {
            c.cwMax.clear();
            for (size_t i = 0; i < mx->size(); ++i) c.cwMax.push_back(mx->at(i).asInt(0));
        } else if (mx && mx->isNumber()) {
            c.cwMax = { mx->asInt() };
        }
    }
    const Json* tokens = m.find("context_window_tokens");
    if (tokens && tokens->isObject()) {
        long long dev = jint(*tokens, { "dev" }, 0);
        if (dev > 0) c.cwDefault = dev;
        long long mx = jint(*tokens, { "max" }, 0);
        if (mx > 0 && c.cwMax.empty()) c.cwMax = { mx };
    }
    c.promptMaxTokens = jint(m, { "prompt_max_tokens" }, c.promptMaxTokens);
    c.maxTokens = jint(m, { "max_tokens" }, c.maxTokens);
    c.maxTurn = (int)jint(m, { "max_turn" }, c.maxTurn);
    // features 可能是 JSON 字符串
    const Json* feat = m.find("features");
    Json featObj;
    if (feat && feat->isString()) Json::parse(feat->asString(), featObj);
    else if (feat && feat->isObject()) featObj = *feat;
    if (featObj.isObject()) {
        const Json* fcw = featObj.find("context_windows");
        if (fcw && fcw->isObject()) {
            const Json* fd = fcw->find("data");
            if (fd && fd->isObject()) {
                c.cwDefault = jint(*fd, { "dev_context" }, c.cwDefault);
                if (c.cwMax.empty()) {
                    long long mc = jint(*fd, { "max_context" }, 0);
                    if (mc) c.cwMax = { mc };
                }
                const Json* mcl = fd->find("max_context_list");
                if (mcl && mcl->isArray() && mcl->size() > 0) {
                    c.cwMax.clear();
                    for (size_t i = 0; i < mcl->size(); ++i) c.cwMax.push_back(mcl->at(i).asInt(0));
                }
                c.maxTurn = (int)jint(*fd, { "max_turns" }, c.maxTurn);
            }
        }
    }
    // R5：内置 reasoning_effort_config / 外部 reasoning_effort_options
    const Json* rec = m.find("reasoning_effort_config");
    if (rec && rec->isObject()) {
        bool support = rec->get("support_thinking", Json(false)).asBool(false);
        const Json* opts = rec->find("options");
        std::vector<std::string> parsed;
        if (support && opts && opts->isArray() && opts->size()) {
            bool bad = false;
            for (size_t i = 0; i < opts->size(); ++i) {
                if (!opts->at(i).isString()) { bad = true; break; }
                std::string v = normalizeEffort(opts->at(i).asString());
                if (v.empty()) { bad = true; break; }
                bool dup = false;
                for (auto& e : parsed)
                    if (e == v) dup = true;
                if (dup) { bad = true; break; }
                parsed.push_back(v);
            }
            if (!bad) {
                std::string defv;
                const Json* dl = rec->find("default_level");
                if (dl && dl->isString()) {
                    size_t a = dl->asString().find_first_not_of(" \t");
                    if (a != std::string::npos) defv = dl->asString().substr(a);
                    size_t b = defv.find_last_not_of(" \t");
                    if (b != std::string::npos) defv = defv.substr(0, b + 1);
                    else defv = "";
                }
                defv = normalizeEffort(defv);
                bool found = false;
                for (auto& e : parsed)
                    if (e == defv) found = true;
                if (!parsed.empty()) {
                    c.supportThinking = true;
                    c.effortOptions = parsed;
                    c.effortDefault = found ? defv : parsed.front();
                }
            }
        }
    }
    const Json* reo = m.find("reasoning_effort_options");
    if (reo && reo->isArray()) {
        for (size_t i = 0; i < reo->size(); ++i) {
            if (!reo->at(i).isString()) continue;
            std::string lv = normalizeEffort(reo->at(i).asString());
            if (!lv.empty() && std::find(c.effortOptionsExt.begin(), c.effortOptionsExt.end(), lv) == c.effortOptionsExt.end())
                c.effortOptionsExt.push_back(lv);
        }
        if (!c.effortOptionsExt.empty()) {
            std::string de = jstr(m, { "default_reasoning_effort" }, "");
            if (!de.empty()) c.effortDefault = de;
            c.supportThinking = true;
        }
    }
    // 视觉能力：模型条目与 features 对象两处都扫；无明确信号默认 true 透传。
    bool sawSignal = false, vision = false;
    detectVision(m, sawSignal, vision);
    if (featObj.isObject()) detectVision(featObj, sawSignal, vision);
    c.vision = sawSignal ? vision : true;
    c.present = true;
}

// 同一模型会按 function 分组返回多份档案。保留一条公开模型记录，
// 但把各档案的能力做并集，尤其不能丢掉只在某一档案中出现的 Max 标记。
static void mergeCaps(ModelCaps& dst, const ModelCaps& src) {
    if (dst.modelName.empty()) dst.modelName = src.modelName;
    if (dst.displayName.empty()) dst.displayName = src.displayName;
    if (dst.provider.empty()) dst.provider = src.provider;
    if (dst.configSource == 0) dst.configSource = src.configSource;
    dst.maxMode = dst.maxMode || src.maxMode;
    dst.ideChatCapable = dst.ideChatCapable || src.ideChatCapable;
    if (dst.ideFunction.empty() && !src.ideFunction.empty()) dst.ideFunction = src.ideFunction;
    if (src.ideChatCapable &&
        src.modelName.find("__dev") != std::string::npos)
        dst.modelName = src.modelName;
    if (dst.maxModelName.empty() && !src.maxModelName.empty()) dst.maxModelName = src.maxModelName;
    dst.present = dst.present || src.present;
    if (src.cwDefault > dst.cwDefault) dst.cwDefault = src.cwDefault;
    for (auto v : src.cwMax) {
        if (std::find(dst.cwMax.begin(), dst.cwMax.end(), v) == dst.cwMax.end()) dst.cwMax.push_back(v);
    }
    if (src.promptMaxTokens > dst.promptMaxTokens) dst.promptMaxTokens = src.promptMaxTokens;
    if (src.maxTokens > dst.maxTokens) dst.maxTokens = src.maxTokens;
    if (src.maxTurn > dst.maxTurn) dst.maxTurn = src.maxTurn;
    dst.supportThinking = dst.supportThinking || src.supportThinking;
    // 视觉能力取并集；仅当两份档案都给出过明确 false 信号时才关闭（默认 true）
    dst.vision = dst.vision || src.vision;
    auto mergeStrings = [](std::vector<std::string>& out, const std::vector<std::string>& in) {
        for (const auto& v : in)
            if (std::find(out.begin(), out.end(), v) == out.end()) out.push_back(v);
    };
    mergeStrings(dst.effortOptions, src.effortOptions);
    mergeStrings(dst.effortOptionsExt, src.effortOptionsExt);
    if (dst.effortDefault.empty() && !src.effortDefault.empty()) dst.effortDefault = src.effortDefault;
    if (dst.rateBase == 0.0 && src.rateBase > 0) dst.rateBase = src.rateBase;
    if (dst.rateMember == 0.0 && src.rateMember > 0) dst.rateMember = src.rateMember;
    if (dst.memberDiscountOff == 0 && src.memberDiscountOff > 0) dst.memberDiscountOff = src.memberDiscountOff;
    if (dst.rateActivity == 0.0 && src.rateActivity > 0) dst.rateActivity = src.rateActivity;
    if (dst.rateActivityBefore == 0.0 && src.rateActivityBefore > 0) dst.rateActivityBefore = src.rateActivityBefore;
    if (dst.rateActivityMember == 0.0 && src.rateActivityMember > 0) dst.rateActivityMember = src.rateActivityMember;
    if (dst.activityType.empty() && !src.activityType.empty()) dst.activityType = src.activityType;
    if (!dst.activityIsFree && src.activityIsFree) {
        dst.activityIsFree = true;
        dst.activityId = src.activityId;
    }
    if (dst.offPeakWindows.empty() && !src.offPeakWindows.empty()) dst.offPeakWindows = src.offPeakWindows;
}

static std::string catalogAccountKey(const Account& a) {
    return a.auth.credentialId + "|" + a.auth.credentialGeneration + "|" + a.auth.userId + "|" + a.auth.tenantId;
}

// ===== 模型表磁盘缓存（stale-while-revalidate）=====
// 启动先读本地快照秒显下拉框，后台再异步刷新覆盖。缓存文件放 exe 同目录，
// 以账号指纹为键：换账号时旧快照不复用，避免显示错账号的倍率。
#include <fstream>
#include <filesystem>

// exeDir() 返回 UTF-8；中文用户名/目录必须用 u8path→宽字符，否则 ofstream 按
// ANSI 解释路径会失败（Credentials.cpp 同样处理）。
static std::filesystem::path modelCachePath() {
    return std::filesystem::u8path(exeDir()) / L"model_cache.json";
}

static Json capsToJson(const ModelCaps& c) {
    Json j = Json::object();
    j.set("configName", Json(c.configName));
    j.set("modelName", Json(c.modelName));
    j.set("displayName", Json(c.displayName));
    j.set("configSource", Json(c.configSource));
    j.set("provider", Json(c.provider));
    j.set("isPreset", Json(c.isPreset));
    j.set("maxMode", Json(c.maxMode));
    j.set("cwDefault", Json((int64_t)c.cwDefault));
    Json cw = Json::array(); for (auto v : c.cwMax) cw.push_back(Json((int64_t)v)); j.set("cwMax", cw);
    j.set("promptMaxTokens", Json((int64_t)c.promptMaxTokens));
    j.set("maxTokens", Json((int64_t)c.maxTokens));
    j.set("maxTurn", Json(c.maxTurn));
    j.set("supportThinking", Json(c.supportThinking));
    Json eo = Json::array(); for (auto& s : c.effortOptions) eo.push_back(Json(s)); j.set("effortOptions", eo);
    Json ex = Json::array(); for (auto& s : c.effortOptionsExt) ex.push_back(Json(s)); j.set("effortOptionsExt", ex);
    j.set("effortDefault", Json(c.effortDefault));
    j.set("present", Json(c.present));
    j.set("vision", Json(c.vision));
    j.set("ideChatCapable", Json(c.ideChatCapable));
    j.set("ideFunction", Json(c.ideFunction));
    j.set("maxModelName", Json(c.maxModelName));
    j.set("rateBase", Json(c.rateBase));
    j.set("rateMember", Json(c.rateMember));
    j.set("memberDiscountOff", Json(c.memberDiscountOff));
    j.set("rateActivity", Json(c.rateActivity));
    j.set("activityIsFree", Json(c.activityIsFree));
    j.set("rateActivityBefore", Json(c.rateActivityBefore));
    j.set("rateActivityMember", Json(c.rateActivityMember));
    j.set("activityType", Json(c.activityType));
    j.set("activityId", Json(c.activityId));
    Json wins = Json::array();
    for (auto& w : c.offPeakWindows) {
        Json o = Json::object();
        Json wd = Json::array(); for (int d : w.weekdays) wd.push_back(Json(d)); o.set("weekdays", wd);
        o.set("startMinute", Json(w.startMinute)); o.set("endMinute", Json(w.endMinute));
        wins.push_back(o);
    }
    j.set("offPeakWindows", wins);
    return j;
}

static ModelCaps capsFromJson(const Json& j) {
    ModelCaps c;
    auto s = [&](const char* k) { return j.get(k, Json("")).asString(); };
    auto b = [&](const char* k, bool d) { const Json v = j.get(k, Json(d)); return v.isBool() ? v.asBool() : d; };
    auto i = [&](const char* k, int64_t d) { return j.get(k, Json(d)).asInt(d); };
    auto dbl = [&](const char* k, double d) { return j.get(k, Json(d)).asDouble(d); };
    c.configName = s("configName"); c.modelName = s("modelName"); c.displayName = s("displayName");
    c.configSource = (int)i("configSource", 1); c.provider = s("provider");
    c.isPreset = b("isPreset", true); c.maxMode = b("maxMode", false);
    c.cwDefault = i("cwDefault", 200000);
    const Json cw = j.get("cwMax", Json::array());
    for (size_t k = 0; k < cw.size(); ++k) c.cwMax.push_back(cw[k].asInt());
    c.promptMaxTokens = i("promptMaxTokens", 936000);
    c.maxTokens = i("maxTokens", 64000);
    c.maxTurn = (int)i("maxTurn", 500);
    c.supportThinking = b("supportThinking", false);
    const Json eo = j.get("effortOptions", Json::array());
    for (size_t k = 0; k < eo.size(); ++k) if (eo[k].isString()) c.effortOptions.push_back(eo[k].asString());
    const Json ex = j.get("effortOptionsExt", Json::array());
    for (size_t k = 0; k < ex.size(); ++k) if (ex[k].isString()) c.effortOptionsExt.push_back(ex[k].asString());
    c.effortDefault = s("effortDefault");
    c.present = b("present", false); c.vision = b("vision", false); c.ideChatCapable = b("ideChatCapable", false);
    c.ideFunction = s("ideFunction"); c.maxModelName = s("maxModelName");
    c.rateBase = dbl("rateBase", 0); c.rateMember = dbl("rateMember", 0);
    c.memberDiscountOff = (int)i("memberDiscountOff", 0);
    c.rateActivity = dbl("rateActivity", 0); c.activityIsFree = b("activityIsFree", false);
    c.rateActivityBefore = dbl("rateActivityBefore", 0); c.rateActivityMember = dbl("rateActivityMember", 0);
    c.activityType = s("activityType"); c.activityId = s("activityId");
    const Json wins = j.get("offPeakWindows", Json::array());
    for (size_t k = 0; k < wins.size(); ++k) {
        ModelCaps::OffPeakWindow w;
        const Json wd = wins[k].get("weekdays", Json::array());
        for (size_t q = 0; q < wd.size(); ++q) w.weekdays.push_back((int)wd[q].asInt());
        w.startMinute = (int)wins[k].get("startMinute", Json(0)).asInt();
        w.endMinute = (int)wins[k].get("endMinute", Json(0)).asInt();
        c.offPeakWindows.push_back(w);
    }
    return c;
}

void ModelCatalog::saveCache(const Account& acc) {
    try {
        Json root = Json::object();
        root.set("version", Json(1));
        root.set("accountKey", Json(catalogAccountKey(acc)));
        Json arr = Json::array();
        { std::lock_guard<std::mutex> lk(m_mtx); for (auto& c : m_cache) arr.push_back(capsToJson(c)); }
        root.set("models", arr);
        std::ofstream out(modelCachePath(), std::ios::binary | std::ios::trunc);
        if (!out) { LOG_W("模型表缓存写入失败：无法打开缓存文件"); return; }
        std::string text = root.dump();
        out << text;
        out.flush();
        LOG_I("模型表缓存已写入：%d 个模型，%d 字节", (int)arr.size(), (int)text.size());
    } catch (const std::exception& e) { LOG_W("模型表缓存写入异常：%s", e.what()); }
      catch (...) { LOG_W("模型表缓存写入异常：未知"); }
}

bool ModelCatalog::loadCache(const Account& acc) {
    try {
        std::ifstream in(modelCachePath(), std::ios::binary);
        if (!in) return false;
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        Json root;
        if (!Json::parse(text, root)) return false;
        if (root.get("version", Json(0)).asInt() != 1) return false;
        if (root.get("accountKey", Json("")).asString() != catalogAccountKey(acc)) return false;
        const Json arr = root.get("models", Json::array());
        if (arr.empty()) return false;
        std::vector<ModelCaps> tmp;
        for (size_t k = 0; k < arr.size(); ++k) {
            ModelCaps c = capsFromJson(arr[k]);
            if (!c.configName.empty()) tmp.push_back(c);
        }
        if (tmp.empty()) return false;
        std::lock_guard<std::mutex> lk(m_mtx);
        m_cache = std::move(tmp);
        m_accountKey = catalogAccountKey(acc);
        m_cacheErr.clear();
        m_everOk.store(true);
        m_attempted = true;
        m_version.fetch_add(1);
        return true;
    } catch (...) { return false; }
}

void ModelCatalog::requestRefresh() {
    std::lock_guard<std::mutex> lk(m_mtx);
    ++m_generation;
    m_cache.clear(); m_accountKey.clear(); m_cacheErr.clear();
    m_attempted = false; m_everOk = false; m_refreshRequested = true;
    m_version.fetch_add(1); m_wake.notify_all();
}

std::vector<ModelCaps> ModelCatalog::all(Account& acc, std::string& err) {
    std::unique_lock<std::mutex> lk(m_mtx);
    m_wake.wait(lk, [this] { return m_attempted; });
    err = m_cacheErr;
    if (acc.retired || m_accountKey != catalogAccountKey(acc)) {
        err = "当前账号的模型目录尚未就绪";
        return {};
    }
    return m_cache;
}

bool ModelCatalog::refreshOnce(Account& acc, std::string& err) {
    unsigned long long generation;
    { std::lock_guard<std::mutex> lk(m_mtx); generation = m_generation; }
    auto cfg = settings::get();
    std::vector<ModelCaps> merged;

    // get_detail_param 是 Trae 当前 chat_v3 可见模型的权威目录，
    // 同时携带 reasoning_effort_config / max_mode / __max 档案信息。
    std::vector<std::string> primaryVisibleNames;
    bool primaryCatalogOk = false;
    bool allCatalogsOk = true;
    http::Headers hd = ideHeaders(acc, cfg->ideVersion, cfg->ideVersionCode, false);
    std::string host;
    { std::lock_guard lock(acc.refreshMtx); host = acc.auth.isSaas() ? acc.auth.host : "https://trae-api-cn.mchost.guru"; }
    auto loadDetailCatalog = [&](const char* functionName) {
        Json body = Json::object();
        body.set("function", Json(functionName));
        body.set("config_names", Json(nullptr));
        body.set("need_prompt", Json(false));
        body.set("current_config_info", Json(nullptr));
        body.set("poly_prompt", Json(true));
        body.set("mode_type", Json(nullptr));
        body.set("agent_type", Json(nullptr));
        auto resp = http::send("POST", host + "/api/ide/v1/get_detail_param",
                                hd, body.dump(), 30000);
        if (!resp.ok()) {
            allCatalogsOk = false;
            err = std::string(functionName) + " HTTP " + std::to_string(resp.status) + ": " + resp.error;
            LOG_W("get_detail_param(%s) 拉取失败: HTTP %d err=%s body=%s", functionName,
                  resp.status, resp.error.c_str(), resp.body.substr(0, 200).c_str());
            return;
        }
        Json j;
        if (!Json::parse(resp.body, j)) {
            allCatalogsOk = false;
            err = std::string(functionName) + " 响应不是合法 JSON";
            LOG_W("get_detail_param(%s) 响应不是合法 JSON", functionName);
            return;
        }
        const Json* data = j.find("data");
        const Json& root = data && data->isObject() ? *data : j;
        const Json* cil = root.find("config_info_list");
        if (!cil || !cil->isArray()) {
            allCatalogsOk = false;
            err = std::string(functionName) + " 响应缺少模型列表";
            return;
        }
        const bool primaryCatalog = _stricmp(functionName, "chat_v3") == 0 ||
                                    _stricmp(functionName, "solo_agent") == 0;
        if (primaryCatalog) primaryCatalogOk = true;
        for (size_t ci = 0; ci < cil->size(); ++ci) {
            const Json& cfgItem = cil->at(ci);
            std::string cfgName = jstr(cfgItem, { "config_name" });
            // solo_coder 是 Trae Code 模式自己的模型表（当前不加载）；
            // chat_v3/solo_agent 按 config_switch 与 invisible 标记收敛。
            bool hidden = jsonBool(cfgItem, "is_invisible_to_user") || !jsonBool(cfgItem, "config_switch", true);
            bool custom = false;
            bool parentMax = jsonBool(cfgItem, "max_mode");
            const Json* parentDisplay = cfgItem.find("display_config");
            if (parentDisplay && parentDisplay->isObject()) {
                custom = jsonBool(*parentDisplay, "is_custom_model");
                parentMax = parentMax || jsonBool(*parentDisplay, "max_mode");
            }
            if (hidden || custom || cfgName.empty()) continue;
            long long detailSource = jint(cfgItem, { "config_source", "configSource" }, 1);
            if (primaryCatalog && detailSource == 1 && !isInternalModelName(cfgName)) {
                bool duplicate = false;
                for (const auto& v : primaryVisibleNames) {
                    if (_stricmp(v.c_str(), cfgName.c_str()) == 0) { duplicate = true; break; }
                }
                if (!duplicate) primaryVisibleNames.push_back(cfgName);
            }
            const Json* mdl = cfgItem.find("model_detail_list");
            if (!mdl || !mdl->isArray()) continue;
            for (size_t mi = 0; mi < mdl->size(); ++mi) {
                const Json& md = mdl->at(mi);
                ModelCaps c;
                // 公共能力在 config_info 条目，档位参数在 model_detail_list，两层合并。
                c.configName = cfgName;
                capsFromModelJson(cfgItem, c);
                c.configName = cfgName;
                capsFromModelJson(md, c);
                if (c.configName.empty()) continue;
                // 详情目录来自 IDE 通道，走 chat_v3/solo_agent function。
                c.ideChatCapable = true;
                std::string rawChatFunction = jstr(md, { "raw_chat_function", "rawChatFunction" });
                c.ideFunction = rawChatFunction.empty() ? functionName : rawChatFunction;
                if (isInternalModelName(c.configName) || c.configSource != 1) continue;
                if (parentMax) c.maxMode = true;
                std::string detailModelName = jstr(md, { "model_name", "modelName" });
                bool isMaxDetail = md.get("max_mode", Json(false)).asBool(false);
                if (!isMaxDetail && detailModelName.size() >= 5 &&
                    detailModelName.compare(detailModelName.size() - 5, 5, "__max") == 0)
                    isMaxDetail = true;
                if (isMaxDetail && !detailModelName.empty()) c.maxModelName = detailModelName;
                if (!md.find("config_source") && cfgItem.find("config_source"))
                    c.configSource = (int)cfgItem.find("config_source")->asInt(1);
                if (c.configSource != 1) continue;
                ModelCaps* tgt = nullptr;
                for (auto& e : merged) {
                    std::string a = e.configName, b = c.configName;
                    for (auto& ch : a) ch = (char)tolower((unsigned char)ch);
                    for (auto& ch : b) ch = (char)tolower((unsigned char)ch);
                    if (a == b) { tgt = &e; break; }
                }
                if (!tgt) merged.push_back(c);
                else mergeCaps(*tgt, c);
            }
        }
    };
    // Trae 当前模型选择器把 chat_v3 / solo_agent 映射成用户可选的主模型目录。
    loadDetailCatalog("chat_v3");
    loadDetailCatalog("solo_agent");
    if (!allCatalogsOk) return false;

    // 按主目录收敛，避免把其他功能目录的专用/已下线模型暴露给客户端。
    if (primaryCatalogOk && !primaryVisibleNames.empty()) {
        auto visible = [&](const std::string& name) {
            for (const auto& v : primaryVisibleNames)
                if (_stricmp(v.c_str(), name.c_str()) == 0) return true;
            return false;
        };
        merged.erase(std::remove_if(merged.begin(), merged.end(),
                                    [&](const ModelCaps& c) { return !visible(c.configName); }),
                     merged.end());
    }
    if (merged.empty()) {
        err = "模型表为空（账号未登录或上游不可达）";
        std::lock_guard<std::mutex> lk(m_mtx);
        m_cacheErr = err;
        return false;
    }
    int modelCount = (int)merged.size();
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        if (acc.retired || generation != m_generation) { err = "账号已切换"; return false; }
        m_cache = std::move(merged);
        m_accountKey = catalogAccountKey(acc);
        m_cacheErr.clear();
        m_everOk.store(true);
        m_version.fetch_add(1);
    }
    LOG_I("模型表已刷新：%d 个模型", modelCount);
    saveCache(acc);  // 落盘快照，供下次启动秒显
    return true;
}

std::vector<ModelCaps> ModelCatalog::cached() const {
    std::lock_guard<std::mutex> lk(m_mtx);
    return m_cache;
}

// 凭据失效自动重发现：模型表加载失败且原因指向账号凭据时，重新从 TRAE
// 客户端 storage.json 读取当前登录态，覆盖 auth/ 缓存里的旧 token。
// 只在"默认目录"来源生效（web 登录由自己的 refresh 机制负责），带 60s 防抖，
// 避免上游短时抖动时反复 discover。返回是否触发了一次重新发现。
static bool autoRediscoverOnAuthFailure(const std::string& err) {
    if (credentials::source() != "default") return false;
    // 只有明确的凭据类失败才重读；纯网络/解析错误交给原有 5 分钟重试。
    bool authRelated =
        err.find("凭据") != std::string::npos ||
        err.find("令牌") != std::string::npos ||
        err.find("401") != std::string::npos ||
        err.find("403") != std::string::npos ||
        err.find("未登录") != std::string::npos ||
        err.find("未发现可用账号") != std::string::npos ||
        err.find("账号未登录") != std::string::npos ||
        err.find("refresh") != std::string::npos;
    if (!authRelated) return false;
    static std::chrono::steady_clock::time_point lastTried{};
    static std::mutex lastMtx;
    auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lk(lastMtx);
        if (lastTried.time_since_epoch().count() != 0 &&
            std::chrono::duration_cast<std::chrono::seconds>(now - lastTried).count() < 60)
            return false;
        lastTried = now;
    }
    std::string derr;
    bool changed = credentials::discover(derr);
    if (changed)
        LOG_I("凭据自动重发现：已从 TRAE 重新读取登录凭据，立即重试模型表");
    else if (!derr.empty())
        LOG_W("凭据自动重发现未成功：%s", derr.c_str());
    return changed;
}

void ModelCatalog::start() {
    if (m_worker.joinable()) return;
    m_worker = std::jthread([this](std::stop_token stop) {
        while (!stop.stop_requested()) {
            unsigned long long generation;
            { std::lock_guard<std::mutex> lk(m_mtx); generation = m_generation; m_refreshRequested = false; }
            std::string err;
            bool ok = false;
            auto& pool = AccountPool::instance();
            // 元数据请求不占聊天并发槽，避免首个聊天等待目录时互相阻塞。
            auto accounts = pool.accounts();
            if (accounts.empty()) {
                err = "未发现可用账号";
            } else {
                auto acc = accounts.front();
                // 首次启动先读磁盘快照，让 UI 下拉框立即显示，不等网络。
                if (!m_everOk.load()) {
                    if (loadCache(*acc)) {
                        LOG_I("模型表已从本地缓存加载（后台刷新中）");
                        std::lock_guard<std::mutex> lk(m_mtx);
                        m_version.fetch_add(1);
                        m_wake.notify_all();
                    }
                }
                if (pool.ensureFreshToken(*acc)) ok = refreshOnce(*acc, err);
                else err = "账号凭据刷新失败";
            }
            if (!ok) {
                LOG_W("模型表刷新失败：%s；5 分钟后重试", err.c_str());
                // 凭据类失败：自动从 TRAE 重新读取登录态并立即重试一轮。
                if (autoRediscoverOnAuthFailure(err)) {
                    std::unique_lock<std::mutex> lk(m_mtx);
                    if (generation != m_generation) continue;  // discover 内 replaceActive 已使 generation 变化
                    continue;  // 立即再跑一轮，用新凭据加载
                }
            }
            std::unique_lock<std::mutex> lk(m_mtx);
            if (generation != m_generation) continue;
            m_cacheErr = err;
            m_attempted = true;
            m_wake.notify_all();
            m_wake.wait_for(lk, stop, std::chrono::seconds(ok ? 3600 : 300), [this] { return m_refreshRequested.load(); });
            m_refreshRequested = false;
        }
    });
}

void ModelCatalog::stop() {
    m_worker.request_stop();
    if (m_worker.joinable()) m_worker.join();
}

bool ModelCatalog::get(Account& acc, const std::string& configName, ModelCaps& out, std::string& err) {
    auto all = this->all(acc, err);
    for (auto& c : all) {
        std::string a = c.configName, b = configName;
        for (auto& ch : a) ch = (char)tolower((unsigned char)ch);
        for (auto& ch : b) ch = (char)tolower((unsigned char)ch);
        if (a == b) {
            out = c;
            return true;
        }
    }
    // display_name 模糊匹配
    for (auto& c : all) {
        std::string d = c.displayName;
        std::string b = configName;
        for (auto& ch : d) ch = (char)tolower((unsigned char)ch);
        for (auto& ch : b) ch = (char)tolower((unsigned char)ch);
        if (!b.empty() && d.find(b) != std::string::npos) {
            out = c;
            return true;
        }
    }
    return false;
}

ModelCatalog& ModelCatalog::instance() {
    static ModelCatalog c;
    return c;
}
