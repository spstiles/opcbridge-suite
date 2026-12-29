#pragma once
#include "workspace_plan.h"
namespace opcbridge::redundancy {
inline constexpr auto handoffKey = "/opcbridge/lab/role/handoff";
inline constexpr auto handoffAckKey = "/opcbridge/lab/role/handoff-ack";
inline constexpr auto switchResultKey = "/opcbridge/lab/role/switchover-result";
inline constexpr int handoffSeconds = 40;
struct Handoff {
    std::string target, request;
    std::int64_t revision = 0;
    explicit operator bool() const { return !target.empty(); }
};
inline Handoff parseHandoff(const std::string &text)
{
    static const std::regex pattern("(peer[12]):([1-9][0-9]*):([a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12})");
    std::smatch match;
    if (!std::regex_match(text, match, pattern)) return {};
    try { return {match[1], match[3], std::stoll(match[2])}; } catch (const std::exception &) { return {}; }
}
inline bool handoffFromOwner(const Handoff &handoff, const std::string &owner, std::int64_t revision)
{ return handoff && !owner.empty() && handoff.target != owner && handoff.revision == revision; }
inline bool handoffAcknowledged(const std::string &request, const std::string &ack)
{ return static_cast<bool>(parseHandoff(request)) && request == ack; }
inline std::string standbyReadinessReason(const Json &first, const Json &second, const std::string &active,
                                         std::int64_t now, bool workspacePending, bool hmiPending, bool allowVacant = false)
{
    if (active != "peer1" && active != "peer2") return "No confirmed active server.";
    if (workspacePending) return "A Workspace change is still being applied.";
    if (hmiPending) return "An HMI setup merge is still in progress.";
    for (const auto &snapshot : {first, second}) {
        const auto role = snapshot.value("role", Json::object());
        if (role.value("switchover_protocol", 0) != 1) return "The role controller update is not active on one server. Complete the update before switching.";
        const auto age = snapshot.value("role_age_ms", now - role.value("updated_ms", std::int64_t{0}));
        if (!role.value("quorum_ok", false) || age < 0 || age >= 12000) return "A role controller has no recent quorum confirmation.";
        const auto member = role.value("member", std::string{});
        const auto owner = role.value("active_node", std::string{});
        if ((member != "peer1" && member != "peer2") || (!allowVacant && owner != active) ||
            (allowVacant && !owner.empty() && owner != active)) return "The servers do not agree on the active role.";
        if (!allowVacant && role.value("detail", "") != (member == active ? "Active" : "Standby")) return "A role controller is not ready.";
        const auto workspace = snapshot.value("workspace", Json::object());
        if (!workspace.value("ready_for_takeover", false)) return "A server has unapplied Workspace settings or a reload in progress.";
        if (!workspace.contains("digest") || !workspace["digest"].is_string() || !std::regex_match(workspace["digest"].get<std::string>(), std::regex("[a-f0-9]{64}"))) return "Workspace comparison is unavailable.";
        if (!snapshot.contains("hmi_revision") || !snapshot["hmi_revision"].is_string() || !std::regex_match(snapshot["hmi_revision"].get<std::string>(), std::regex("[a-f0-9]{64}"))) return "HMI comparison is unavailable.";
    }
    if (first.at("role").at("member") == second.at("role").at("member")) return "The standby identity could not be confirmed.";
    if (first.at("workspace").at("digest") != second.at("workspace").at("digest")) return "Applied Workspaces differ between servers.";
    if (first.at("hmi_revision") != second.at("hmi_revision")) return "HMI screens, images or startup settings differ between servers.";
    return {};
}
} // namespace opcbridge::redundancy
