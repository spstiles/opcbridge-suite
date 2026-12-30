#define main native_role_entrypoint
#include "../../redundancy/role.cpp"
#undef main
#include "../../opcbridge/redundancy_system_tags.h"
#include <iostream>
namespace sr = opcbridge::redundancy;
int checks = 0;
void check(bool value) { ++checks; if (!value) throw std::runtime_error("Switchover check failed: " + std::to_string(checks)); }
struct FakeEtcd {
    std::string member;
    std::vector<Json> states;
    mutable std::size_t next = 0;
    std::vector<std::string> *events;
    Json roles() const { if (next == states.size()) { stopping = 1; return Json::object(); } return states.at(next++); }
    Json request(std::initializer_list<std::string> args, const std::string &body = {}) const {
        const std::vector<std::string> command(args);
        if (command.at(0) == "txn") { events->push_back(body); return {{"succeeded", true}}; }
        const auto action = command.at(1); events->push_back("lease " + action);
        if (action == "grant") return {{"ID", 11}};
        if (action == "keep-alive") return {{"ID", 11}, {"TTL", 10}};
        return Json::object();
    }
};
struct FakeAuthority {
    std::vector<std::string> *events;
    bool safe = true;
    void refresh(Millis, Millis) { events->push_back("grant"); }
    bool withdraw() { events->push_back("withdraw-and-drain"); return safe; }
};
const std::string requestId = "12345678-1234-1234-1234-123456789abc";
const std::string requestText = "peer2:9:" + requestId;
Json active(const std::string &owner, int revision = 9) { return {{"value", sr::base64Encode(owner)}, {"mod_revision", revision}, {"lease", 11}}; }
Json requestRow() { return {{"value", sr::base64Encode(requestText)}, {"mod_revision", 12}, {"lease", 31}}; }
RoleHooks hooks(bool ready) {
    RoleHooks result; result.publish = [](const auto &, bool, const auto &, const auto &, const auto &) {};
    result.wait = [] {}; result.ready = [ready](const auto &) { return ready; }; return result;
}
int main() {
    try {
        check(sr::parseHandoff(requestText).revision == 9);
        check(!sr::parseHandoff("peer2:0:" + requestId));
        check(!sr::parseHandoff("peer3:9:" + requestId));
        check(sr::handoffFromOwner(sr::parseHandoff(requestText), "peer1", 9));
        check(!sr::handoffFromOwner(sr::parseHandoff(requestText), "peer1", 10));
        check(!sr::handoffAcknowledged(requestText, "other"));
        const Json handoff{{handoffKey, requestRow()}, {handoffAckKey, requestRow()}};
        const Json source{{activeKey, active("peer1")}};
        auto confirmed = source; confirmed[handoffKey] = requestRow(); confirmed[handoffAckKey] = requestRow();
        for (const bool safe : {true, false}) {
            std::vector<std::string> events;
            FakeEtcd etcd{"peer1", {Json::object(), source, confirmed, handoff}, 0, &events};
            FakeAuthority authority{&events, safe}; stopping = 0;
            runRole(etcd, authority, "192.0.2.100", hooks(true));
            const auto grant = std::find(events.begin(), events.end(), "grant");
            const auto drain = std::find(events.begin(), events.end(), "withdraw-and-drain");
            const auto revoke = std::find(events.begin(), events.end(), "lease revoke");
            check(grant != events.end() && drain > grant);
            check(safe ? revoke > drain && revoke != events.end() : revoke == events.end());
            check(std::count(events.begin(), events.end(), "lease grant") == 1); // Old primary must not retake an acknowledged handoff.
        }
        for (const bool ready : {true, false}) {
            std::vector<std::string> events;
            auto requested = source; requested[handoffKey] = requestRow();
            Json target{{activeKey, active("peer2", 20)}};
            FakeEtcd etcd{"peer2", ready ? std::vector<Json>{requested, handoff, target} : std::vector<Json>{requested, handoff}, 0, &events};
            FakeAuthority authority{&events}; stopping = 0;
            runRole(etcd, authority, "192.0.2.100", hooks(ready));
            const auto ack = std::find_if(events.begin(), events.end(), [](const auto &text) { return text.find("put " + std::string(handoffAckKey)) != std::string::npos; });
            check(ready ? ack != events.end() : ack == events.end());
            check(std::count(events.begin(), events.end(), "lease grant") == (ready ? 1 : 0));
            if (ready) {
                const auto acquire = std::find_if(events.begin(), events.end(), [](const auto &text) { return text.find("put " + std::string(activeKey)) != std::string::npos; });
                check(acquire != events.end() && acquire > ack);
                check(acquire->find("del " + std::string(handoffKey)) != std::string::npos && acquire->find("del " + std::string(handoffAckKey)) != std::string::npos);
            }
        }
        for (const auto phase : {"committed", "awaiting_witness", "adding_learner", "enrolling", "restoration_required", "promoting", "restoring_hmi", "workspace_restoration_required", "restoring_workspace", "accounts_restoration_required", "restoring_accounts", "verifying", "admitting"}) {
            const Json held{{sr::replacementKey, {{"value", sr::base64Encode(sr::base64Encode(Json{{"phase", phase}, {"source_member", "peer1"}, {"failed_member", "peer2"}}.dump()))}, {"mod_revision", 15}}}};
            check(!sr::replacementRoleEligible(held, "peer2") && sr::replacementRoleEligible(held, "peer1"));
            std::vector<std::string> events;
            FakeEtcd etcd{"peer2", {held, held}, 0, &events};
            FakeAuthority authority{&events}; stopping = 0;
            runRole(etcd, authority, "192.0.2.100", hooks(true));
            check(std::count(events.begin(), events.end(), "lease grant") == 0 && std::count(events.begin(), events.end(), "grant") == 0);
        }
        const std::int64_t now = 100000;
        const auto snapshot = [&](const std::string &member) { return Json{{"role", {{"member", member}, {"updated_ms", now}, {"quorum_ok", true}, {"switchover_protocol", 1}, {"active_node", "peer1"}, {"detail", member == "peer1" ? "Active" : "Standby"}}}, {"workspace", {{"digest", std::string(64, 'a')}, {"ready_for_takeover", true}}}, {"hmi_revision", std::string(64, 'b')}}; };
        const auto first = snapshot("peer1"); auto second = snapshot("peer2");
        check(sr::standbyReadinessReason(first, second, "peer1", now, false, false).empty());
        second["role"].erase("switchover_protocol");
        check(sr::standbyReadinessReason(first, second, "peer1", now, false, false).find("role controller update") != std::string::npos);
        second = snapshot("peer2");
        second["hmi_revision"] = std::string(64, 'c'); check(!sr::standbyReadinessReason(first, second, "peer1", now, false, false).empty()); second = snapshot("peer2");
        second["workspace"]["ready_for_takeover"] = false; check(!sr::standbyReadinessReason(first, second, "peer1", now, false, false).empty()); second = snapshot("peer2");
        check(!sr::standbyReadinessReason(first, second, "peer1", now, true, false).empty());
        check(!sr::standbyReadinessReason(first, second, "peer1", now, false, true).empty());
        second["role"]["updated_ms"] = now - 13000; check(!sr::standbyReadinessReason(first, second, "peer1", now, false, false).empty());
        check(opcbridge::redundancyCommandWritable(opcbridge::redundancySwitchTag));
        check(!opcbridge::redundancyCommandWritable("System/Redundancy/ActiveNode"));
        const auto defaults = opcbridge::redundancySystemTags(Json::object());
        const auto state = std::find_if(defaults.begin(), defaults.end(), [](const auto &row) { return row.name == "System/Redundancy/SwitchoverState"; });
        check(state->value == "unavailable");
        const auto rows = opcbridge::redundancySystemTags({{"agent_connected", true}, {"quorum_ok", true}, {"standby_ready", true}, {"switchover", {{"phase", "requested"}, {"id", requestId}}}});
        const auto command = std::find_if(rows.begin(), rows.end(), [](const auto &row) { return row.name == opcbridge::redundancySwitchTag; });
        check(command->value == false);
        std::cout << checks << " native switchover checks passed\n";
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
