#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "../../redundancy/witness_replacement.h"
#include <iostream>
using namespace opcbridge::redundancy;
struct WitnessListener {
    EnrollmentService &service;
    std::thread thread;
    explicit WitnessListener(EnrollmentService &value) : service(value), thread([&] { service.listen(); }) {}
    ~WitnessListener() { service.stop(); if (thread.joinable()) thread.join(); }
};
static int checks = 0;
void check(bool value) { ++checks; if (!value) throw std::runtime_error("Witness replacement check failed: " + std::to_string(checks)); }
template<class F> void rejects(F action) { bool rejected = false; try { action(); } catch (const std::exception &) { rejected = true; } check(rejected); }

void scenario(const fs::path &base, const fs::path &cluster, bool sameAddress, bool changeActive)
{
    const auto hosts = members(readJson(cluster / "peer1/etcd.json"));
    const std::string address = sameAddress ? hosts.at("witness").get<std::string>() : "192.0.2.6";
    const auto first = base / "first", second = base / "second", target = base / "target";
    const auto ca = readText(cluster / "ca.crt");
    const auto material = RecoveryAuthority::fromInitialCluster(cluster);
    const std::int64_t now = 100000;
    for (const auto &entry : std::vector<std::pair<fs::path, std::string>>{{first, "peer1"}, {second, "peer2"}}) {
        createPrivateDirectory(entry.first / "enrollment");
        fs::copy(cluster / entry.second, entry.first / "peer", fs::copy_options::recursive);
        RecoveryAuthority(entry.first).install(material, ca);
        writeJson(entry.first / "enrollment/activation.json", {{"phase", "enabled"}, {"shared_address", "192.0.2.50"}});
        writeJson(entry.first / "enrollment/accounts.json", {{"source", "peer1"}, {"shared_login_verified", true}});
        writeJson(entry.first / "member-names.json", {{"peer1", "server-one"}, {"peer2", "server-two"}, {"witness", "old-witness"}});
        writeAtomic(entry.first / "workspace-sentinel", "existing Workspace"); writeAtomic(entry.first / "hmi-sentinel", "existing HMI");
    }
    createPrivateDirectory(target / "enrollment");
    EnrollmentDependencies enrolled;
    enrolled.quorum = [](const auto &) { return true; };
    EnrollmentService firstEnrollment(first, "peer", getgid(), enrolled), secondEnrollment(second, "peer", getgid(), enrolled);
    bool targetEnrolled = false, oldOnline = false, peerOnline = true, validTarget = true;
    int enrollmentCalls = 0;
    Json membership = Json::array();
    const Json oldId = Json::parse("18446744073709551615"), newId = Json::parse("18446744073709551612");
    for (const auto member : {"peer1", "peer2", "witness"}) membership.push_back({{"ID", std::string(member) == "witness" ? oldId : Json(std::string(member) == "peer1" ? 1 : 2)},
        {"name", member}, {"peerURLs", Json::array({"https://" + hosts.at(member).get<std::string>() + ":2380"})}, {"isLearner", false}});
    EnrollmentDependencies targetDependencies;
    targetDependencies.quorum = [](const auto &) { return true; };
    targetDependencies.startServices = [&](const auto &instance) {
        check(instance == "witness"); targetEnrolled = true;
        for (auto &entry : membership) if (entry.at("ID") == newId) entry["name"] = "witness";
    };
    EnrollmentService targetEnrollment(target, "witness", getgid(), targetDependencies);
    targetEnrollment.bind(base / "target-run", "127.0.0.1", 0);
    WitnessListener listener(targetEnrollment);
    check(bootstrapRequest("127.0.0.1", std::nullopt, "/identity", nullptr, targetEnrollment.port()).at("witness_replacement_protocol") == 1);
    Json records{{activeRoleKey, {{"value", base64Encode("peer1")}, {"mod_revision", 7}, {"lease", 55}}}};
    std::int64_t revision = 10;
    bool loseCommit = true, loseRemove = true, loseAdd = true, loseEnroll = true, refusePromotion = true, losePromotion = true;
    int removes = 0, adds = 0, promotions = 0;
    const auto roleFiles = [&] (const std::string &active) {
        for (const auto &entry : std::vector<std::pair<fs::path, std::string>>{{first, "peer1"}, {second, "peer2"}})
            writeJson(entry.first / "role.json", {{"member", entry.second}, {"active_node", active}, {"detail", entry.second == active ? "Active" : "Standby"}, {"quorum_ok", true}, {"updated_ms", now}});
    };
    roleFiles("peer1");
    const auto reader = [&] { return records; };
    const auto transaction = [&](const std::vector<std::string> &compares, const std::vector<std::string> &writes) {
        for (const auto &compare : compares) {
            std::smatch parsed;
            if (!std::regex_match(compare, parsed, std::regex("mod\\(\\\"([^\\\"]+)\\\"\\) = \\\"([0-9]+)\\\""))) throw std::runtime_error("Unexpected quorum comparison");
            if (recordRevision(records.value(parsed[1].str(), Json::object())) != std::stoll(parsed[2].str())) return false;
        }
        bool committed = false;
        for (const auto &write : writes) {
            check(write.rfind("put ", 0) == 0);
            const auto split = write.find(' ', 4); const auto key = write.substr(4, split - 4);
            records[key] = {{"value", base64Encode(write.substr(split + 1))}, {"mod_revision", ++revision}};
            if (key == replacementKey && readWorkspacePlan(records[key]).at("phase") == "committed") committed = true;
        }
        if (committed && loseCommit) { loseCommit = false; throw std::runtime_error("Lost commit response"); }
        return true;
    };
    const auto request = [&](const std::vector<std::string> &args, const std::string &) -> Json {
        if (args == std::vector<std::string>{"member", "list"}) return {{"members", membership}};
        if (args.size() == 3 && args[0] == "member" && args[1] == "remove") {
            check(args[2] == quorumIdHex(oldId)); ++removes;
            for (auto it = membership.begin(); it != membership.end();) { if (it->at("ID") == oldId) it = membership.erase(it); else ++it; }
            if (loseRemove) { loseRemove = false; throw std::runtime_error("Lost retirement response"); }
            return Json::object();
        }
        if (args.size() == 5 && args[0] == "member" && args[1] == "add") {
            check(args[2] == "witness" && args[3] == "--peer-urls=https://" + address + ":2380" && args[4] == "--learner"); ++adds;
            membership.push_back({{"ID", newId}, {"name", ""}, {"peerURLs", Json::array({"https://" + address + ":2380"})}, {"isLearner", true}});
            if (loseAdd) { loseAdd = false; throw std::runtime_error("Lost learner response"); }
            return Json::object();
        }
        if (args.size() == 3 && args[1] == "promote") {
            check(args[2] == quorumIdHex(newId)); ++promotions;
            if (refusePromotion) { refusePromotion = false; throw std::runtime_error("Learner is not caught up"); }
            // Match etcd's protobuf JSON: false isLearner is omitted for a voter.
            // An explicit false in every fixture masked a final-verification bug.
            for (auto &entry : membership) if (entry.at("ID") == newId) entry.erase("isLearner");
            if (losePromotion) { losePromotion = false; throw std::runtime_error("Lost promotion response"); }
            return Json::object();
        }
        throw std::runtime_error("Unexpected quorum mutation");
    };
    WitnessReplacement *firstCoordinator = nullptr, *secondCoordinator = nullptr;
    const auto dependencies = [&](const fs::path &root) {
        WitnessReplacementDependencies value;
        value.now = [=] { return now; }; value.roleStatus = root / "role.json";
        value.available = [&](const auto &, const auto &host, const auto &member) {
            if (member != "witness") return peerOnline;
            if (targetEnrolled && host == address) return true;
            if (!oldOnline) throw std::runtime_error("Offline witness connection failed");
            return oldOnline;
        };
        value.identity = [&](const auto &host) { check(host == address); return Json{{"instance", validTarget ? "witness" : "peer"}, {"enrolled", false}, {"hostname", "new-witness"}, {"witness_replacement_protocol", 1}}; };
        value.peer = [&, root](const auto &, const auto &, const auto &body) {
            return (root == first ? secondCoordinator : firstCoordinator)->dispatch("/witness-replacement-peer", body);
        };
        value.enroll = [&](const auto &host, const auto &body) {
            check(host == address && !body.contains("recovery")); ++enrollmentCalls;
            const auto result = bootstrapRequest("127.0.0.1", std::nullopt, "/witness-replacement-enroll", body, targetEnrollment.port());
            if (loseEnroll) { loseEnroll = false; throw std::runtime_error("Lost enrollment response"); }
            return result;
        };
        value.systemCommand = [&](const auto &args) {
            check(args == std::vector<std::string>{"systemctl", "--no-block", "try-restart", "opcbridge-lab-screen-sync.service"}); return CommandResult{0, ""};
        };
        return value;
    };
    WitnessReplacement firstRunner(first, firstEnrollment, dependencies(first), reader, transaction, request);
    WitnessReplacement secondRunner(second, secondEnrollment, dependencies(second), reader, transaction, request);
    firstCoordinator = &firstRunner; secondCoordinator = &secondRunner;
    const Json input{{"replacement_address", address}};
    oldOnline = true; rejects([&] { firstRunner.dispatch("/witness-replacement-preview", input); }); oldOnline = false;
    peerOnline = false; rejects([&] { firstRunner.dispatch("/witness-replacement-preview", input); }); peerOnline = true;
    validTarget = false; rejects([&] { firstRunner.dispatch("/witness-replacement-preview", input); }); validTarget = true;
    rejects([&] { secondRunner.dispatch("/witness-replacement-preview", input); });
    for (const auto &invalid : {hosts.at("peer1").get<std::string>(), std::string("192.0.2.50"), std::string("127.0.0.1")})
        rejects([&] { firstRunner.dispatch("/witness-replacement-preview", {{"replacement_address", invalid}}); });
    auto prepared = firstRunner.dispatch("/witness-replacement-preview", input).at("replacement");
    const Json op{{"operation_id", prepared.at("operation_id")}};
    firstRunner.dispatch("/witness-replacement-prepare", op);
    check(replacementRoleEligible(records, "peer1") && replacementRoleEligible(records, "peer2"));
    rejects([&] { firstRunner.dispatch("/witness-replacement-execute", op); });
    check(readWorkspacePlan(records.at(replacementKey)).at("phase") == "committed");
    check(fs::exists(second / "enrollment/witness-replacement-running.json"));
    check(records.dump().find("PRIVATE KEY") == std::string::npos);
    rejects([&] { firstRunner.dispatch("/witness-replacement-cancel", op); });
    peerOnline = false; firstRunner.maintenance(); check(removes == 0); peerOnline = true;
    firstRunner.maintenance(); check(removes == 1); // Lost removal response is reconciled.
    firstRunner.maintenance(); check(readWorkspacePlan(records.at(replacementKey)).at("phase") == "witness_metadata");
    WitnessReplacement *runner = &firstRunner;
    if (changeActive) {
        records[activeRoleKey] = {{"value", base64Encode("peer2")}, {"mod_revision", ++revision}, {"lease", 56}};
        roleFiles("peer2"); runner = &secondRunner;
    }
    // Reconstructed coordinators read the durable journals and authoritative
    // quorum state; response loss must not create duplicate voters or learners.
    for (int step = 0; step < 30 && readWorkspacePlan(records.at(replacementKey)).at("phase") != "completed"; ++step) runner->maintenance();
    const auto finalPlan = readWorkspacePlan(records.at(replacementKey));
    check(finalPlan.at("phase") == "completed");
    check(removes == 1 && adds == 1 && promotions == 2 && enrollmentCalls == 2);
    check(replacementRoleEligible(records, "peer1") && replacementRoleEligible(records, "peer2"));
    check(membership.size() == 3 && targetEnrolled);
    for (const auto &entry : membership) check(entry.at("ID") != oldId && !entry.value("isLearner", false));
    for (const auto &root : {first, second}) {
        check(members(readJson(root / "peer/etcd.json")).at("witness") == address);
        check(readJson(root / "enrollment/accounts.json").at("shared_login_verified") == true);
        check(readText(root / "workspace-sentinel") == "existing Workspace" && readText(root / "hmi-sentinel") == "existing HMI");
        check(RecoveryAuthority(root).load(ca).at("member_certificates").at("witness") == readText(target / "witness/member.crt"));
    }
    check(readJson(target / "witness/etcd.json").at("initial-cluster-state") == "existing");
    firstRunner.maintenance(); secondRunner.maintenance();
    check(!fs::exists(first / "enrollment/witness-replacement-running.json") && !fs::exists(second / "enrollment/witness-replacement-running.json"));
    rejects([&] { runner->dispatch("/witness-replacement-peer", {{"action", "metadata"}, {"operation_id", op.at("operation_id")}}); });
}
int main() {
    fs::path root;
    try {
        root = fs::temp_directory_path() / ("opcbridge-witness-replacement-test-" + randomHex(8));
        createPrivateDirectory(root); initializeNativeCluster(root / "cluster", {"192.0.2.1", "192.0.2.2", "192.0.2.3"});
        scenario(root / "same", root / "cluster", true, false);
        scenario(root / "new", root / "cluster", false, true);
        fs::remove_all(root); std::cout << checks << " native witness replacement checks passed\n"; return 0;
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; if (!root.empty()) fs::remove_all(root); return 1; }
}
