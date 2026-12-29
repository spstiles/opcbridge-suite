#pragma once
#include "workspace_plan.h"
#include <set>
namespace opcbridge::redundancy {
class HmiSyncRetry : public std::runtime_error { public: using std::runtime_error::runtime_error; };
inline void checkHmiRetry(const Json &body) {
    const auto code = body.is_object() ? body.value("code", Json(nullptr)) : Json(nullptr);
    if (code == "hmi_busy" || code == "concurrent_edit" || code == "source_changed" || code == "hmi_sync_retry")
        throw HmiSyncRetry(body.value("error", "Wait for the HMI save to finish."));
}
inline std::string hmiSyncDecision(bool known, const Json &baseline, const Json &local, const Json &desired, bool startup = false)
{
    if (local == desired) return "match";
    if ((known && local == baseline) || (!known && (startup ? local == Json("") : local.is_null()) && !desired.is_null())) return "copy";
    return "conflict";
}
inline std::set<std::string> hmiSyncPaths(const Json &local, const Json &remote, const Json &baseline)
{
    std::set<std::string> result;
    for (const auto &files : {local, remote, baseline}) for (const auto &entry : files.items()) result.insert(entry.key());
    return result;
}
inline bool hmiStartupAvailable(const Json &localFiles, const Json &sourceFiles, const std::string &startup)
{
    if (startup.empty()) return true;
    const auto normalized = std::regex_replace(startup, std::regex("\\.(screen|jsonc)$", std::regex::icase), "");
    for (const auto &entry : sourceFiles.items())
        if (entry.key().rfind("screens/", 0) == 0 && std::regex_replace(entry.key().substr(8), std::regex("\\.(screen|jsonc)$", std::regex::icase), "") == normalized)
            return localFiles.contains(entry.key()) && localFiles.at(entry.key()) == entry.value();
    return false;
}
inline bool hmiHistoryMatches(const Json &catalog)
{
    const auto &base = catalog.at("sync_base");
    if (!base.value("startup_known", false) || base.at("startup") != catalog.at("startup")) return false;
    for (const auto &key : hmiSyncPaths(catalog.at("files"), Json::object(), base.at("files")))
        if (!base.at("files").contains(key) || base.at("files").at(key) != catalog.at("files").value(key, Json(nullptr))) return false;
    return true;
}
} // namespace opcbridge::redundancy
