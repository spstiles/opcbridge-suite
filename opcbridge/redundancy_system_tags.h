#pragma once
#include <nlohmann/json.hpp>
#include <string>
#include <vector>
namespace opcbridge {
inline constexpr auto redundancySwitchTag = "System/Redundancy/RequestSwitchover";
inline bool redundancyCommandWritable(const std::string &name) { return name == redundancySwitchTag; }
struct RedundancySystemTag { std::string name, datatype; nlohmann::json value; };
inline std::vector<RedundancySystemTag> redundancySystemTags(const nlohmann::json &summary)
{
    using Json = nlohmann::json;
    const auto field = [&](const char *key, Json fallback) {
        const auto it = summary.find(key);
        return it != summary.end() && it->type() == fallback.type() ? *it : fallback;
    };
    const auto connected = field("agent_connected", false).get<bool>();
    const auto ready = connected && field("quorum_ok", false).get<bool>() && field("standby_ready", false).get<bool>();
    std::vector<RedundancySystemTag> rows;
    const auto add = [&](const std::string &name, const std::string &type, Json value) { rows.push_back({"System/Redundancy/" + name, type, value}); };
    add("AgentConnected", "bool", connected);
    add("QuorumOK", "bool", field("quorum_ok", false));
    add("ActiveNode", "string", field("active_node", ""));
    add("ActiveServer", "string", field("active_hostname", ""));
    add("StandbyServer", "string", field("standby_hostname", ""));
    add("StandbyReachable", "bool", field("standby_reachable", false));
    add("StandbyReady", "bool", ready);
    add("StandbyNotReadyReason", "string", ready ? Json("") : field("standby_not_ready_reason", "Redundancy service unavailable."));
    add("ScreenSyncState", "string", field("screen_sync_state", "unknown"));
    const auto numeric = summary.value("last_sync_time_ms", Json(0));
    add("LastSyncTimeMs", "int64", numeric.is_number_integer() ? numeric : Json(0));
    add("RequestSwitchover", "bool", false); // Momentary command; it never latches on.
    const auto result = connected ? summary.value("switchover", Json::object()) : Json::object();
    const auto state = result.is_object() && result.contains("phase") && result["phase"].is_string() ? result["phase"].get<std::string>() : connected ? "idle" : "unavailable";
    add("SwitchoverInProgress", "bool", state == "requested");
    add("SwitchoverState", "string", state);
    add("SwitchoverMessage", "string", result.is_object() && result.contains("message") && result["message"].is_string() ? result["message"] : Json(connected ? "" : "Redundancy service unavailable."));
    add("SwitchoverRequestId", "string", result.is_object() && result.contains("id") && result["id"].is_string() ? result["id"] : Json(""));
    const auto time = result.is_object() ? result.value("updated_ms", Json(0)) : Json(0);
    add("SwitchoverTimeMs", "int64", time.is_number_integer() ? time : Json(0));
    return rows;
}
} // namespace opcbridge
