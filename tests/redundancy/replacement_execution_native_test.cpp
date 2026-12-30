#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "../../redundancy/replacement_coordinator.h"
#include "../../redundancy/replacement_target.h"
#include <iostream>
#include <atomic>

using namespace opcbridge::redundancy;
static int checks = 0;
void check(bool condition) { ++checks; if (!condition) throw std::runtime_error("Replacement execution check failed: " + std::to_string(checks)); }
template<class Function> void rejected(Function function) { bool failed = false; try { function(); } catch (const std::exception &) { failed = true; } check(failed); }
struct Listener {
    EnrollmentService &service;
    std::thread thread;
    explicit Listener(EnrollmentService &value) : service(value), thread([&] { service.listen(); }) {}
    ~Listener() { service.stop(); if (thread.joinable()) thread.join(); }
};
static std::unique_ptr<X509, decltype(&X509_free)> cert(const std::string &text)
{
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(text.data(), static_cast<int>(text.size())), BIO_free);
    return {PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr), X509_free};
}
void scenario(const fs::path &base, const fs::path &cluster, const std::string &sourceMember, bool sameAddress)
{
    const std::string failed = sourceMember == "peer1" ? "peer2" : "peer1";
    const auto initial = members(readJson(cluster / sourceMember / "etcd.json"));
    const std::string replacementAddress = sameAddress ? initial.at(failed).get<std::string>() : "192.0.2.4";
    const auto source = base / "source", witness = base / "witness", target = base / "target", units = base / "units";
    createPrivateDirectory(source / "enrollment"); createPrivateDirectory(witness / "enrollment"); createPrivateDirectory(target / "enrollment");
    fs::copy(cluster / sourceMember, source / "peer", fs::copy_options::recursive);
    fs::copy(cluster / "witness", witness / "witness", fs::copy_options::recursive);
    chmod((source / "peer/etcd.json").c_str(), 0640); chmod((witness / "witness/etcd.json").c_str(), 0640);
    const auto sourceBefore = readJson(source / "peer/etcd.json");
    struct stat sourceMode{}, witnessMode{};
    check(stat((source / "peer/etcd.json").c_str(), &sourceMode) == 0);
    check(stat((witness / "witness/etcd.json").c_str(), &witnessMode) == 0);
    RecoveryAuthority(source).install(RecoveryAuthority::fromInitialCluster(cluster), readText(source / "peer/ca.crt"));
    writeJson(source / "enrollment/activation.json", {{"phase", "enabled"}, {"shared_address", "192.0.2.50"}});
    writeJson(source / "member-names.json", {{"peer1", "first-host"}, {"peer2", "second-host"}, {"witness", "witness-host"}});
    writeJson(source / "enrollment/accounts.json", {{"source", failed}, {"source_address", initial.at(failed)}, {"shared_login_verified", true}});
    const auto rolePath = source / "role.json";
    const std::int64_t now = 1000000, authority = 7;
    writeJson(rolePath, {{"member", sourceMember}, {"active_node", sourceMember}, {"detail", "Active"}, {"quorum_ok", true}, {"updated_ms", now}, {"shared_address", "192.0.2.50"}});
    const auto roleBefore = readText(rolePath);
    EnrollmentDependencies sourceDependencies;
    sourceDependencies.quorum = [](const auto &) { return true; };
    sourceDependencies.startServices = [](const auto &) { throw std::runtime_error("Source enrollment must not restart services"); };
    EnrollmentService sourceEnrollment(source, "peer", getgid(), sourceDependencies);
    const Json targetInterfaces = Json::array({{{"ifname", "ens33"}, {"addr_info", Json::array({{{"local", replacementAddress}, {"prefixlen", 24}}})}}});
    EnrollmentDependencies targetDependencies;
    targetDependencies.interfaces = [&] { return targetInterfaces; };
    targetDependencies.quorum = [](const auto &) { return true; };
    targetDependencies.startServices = [](const auto &) { throw std::runtime_error("Replacement must not use ordinary service startup"); };
    EnrollmentService targetEnrollment(target, "peer", getgid(), targetDependencies);
    std::atomic<bool> guarded{false};
    std::mutex commandMutex;
    std::vector<std::vector<std::string>> targetCommands;
    ReplacementTargetDependencies targetSteps;
    targetSteps.interfaces = [&] { return targetInterfaces; };
    targetSteps.guard = [&] { return guarded.load(); };
    targetSteps.wait = [] {};
    targetSteps.systemCommand = [&](const auto &args) { std::lock_guard<std::mutex> lock(commandMutex); targetCommands.push_back(args); return CommandResult{0, ""}; };
    ReplacementTarget targetInstaller(target, units, targetEnrollment, targetSteps);
    targetEnrollment.setSetupHandler([&](const auto &path, const auto &body) { if (path != "/replacement-enroll") throw std::invalid_argument("Unexpected target action"); return targetInstaller.install(body); });
    targetEnrollment.bind(base / "target-run", "127.0.0.1", 0);
    Listener listener(targetEnrollment);
    const auto pairingCode = targetEnrollment.pairingCode();
    Json records{{activeRoleKey, {{"value", base64Encode(sourceMember)}, {"mod_revision", authority}, {"lease", 55}}}};
    const Json memberIds{{"peer1", Json::parse("18446744073709551613")}, {"peer2", Json::parse("18446744073709551614")}, {"witness", Json::parse("18446744073709551615")}};
    const auto learnerId = Json::parse("18446744073709551612");
    Json membership = Json::array();
    for (const auto name : {"peer1", "peer2", "witness"}) membership.push_back({{"ID", memberIds.at(name)}, {"name", name}, {"peerURLs", Json::array({"https://" + initial.at(name).get<std::string>() + ":2380"})}, {"isLearner", false}});
    const Json oldId = memberIds.at(failed);
    std::int64_t revision = 20;
    int removeCalls = 0, addCalls = 0, restartCalls = 0, enrollCalls = 0, witnessAcks = 0, promoteCalls = 0, restoreCalls = 0, workspaceCalls = 0;
    int accountCalls = 0, verifyCalls = 0, enableCalls = 0, finishCalls = 0;
    bool loseCommitReply = true, loseRemoveReply = true, loseAddReply = true, oldOnline = false;
    const auto transaction = [&](const std::vector<std::string> &compares, const std::vector<std::string> &writes) {
        for (const auto &compare : compares) {
            std::smatch parsed;
            if (!std::regex_match(compare, parsed, std::regex("mod\\(\\\"([^\\\"]+)\\\"\\) = \\\"([0-9]+)\\\""))) throw std::runtime_error("Unexpected quorum comparison");
            if (recordRevision(records.value(parsed[1].str(), Json::object())) != std::stoll(parsed[2].str())) return false;
        }
        bool committed = false;
        for (const auto &write : writes) {
            check(write.rfind("put ", 0) == 0);
            const auto space = write.find(' ', 4);
            const auto key = write.substr(4, space - 4), value = write.substr(space + 1);
            records[key] = {{"value", base64Encode(value)}, {"mod_revision", ++revision}};
            if (key == replacementWitnessAckKey) ++witnessAcks;
            if (key == replacementKey && readWorkspacePlan(records[key]).value("phase", "") == "committed") committed = true;
        }
        if (committed && loseCommitReply) { loseCommitReply = false; throw std::runtime_error("Simulated lost commit reply"); }
        return true;
    };
    const auto request = [&](const std::vector<std::string> &args, const auto &) -> Json {
        if (args == std::vector<std::string>{"lease", "grant", "12"}) return {{"ID", 99}};
        if (args.size() == 4 && args[0] == "put" && args[1] == replacementWitnessCapabilityKey && args[3] == "--lease=63") {
            records[replacementWitnessCapabilityKey] = {{"value", base64Encode(args[2])}, {"mod_revision", ++revision}, {"lease", 99}}; return Json::object();
        }
        if (args == std::vector<std::string>{"member", "list"}) return {{"members", membership}};
        if (args.size() == 3 && args[0] == "member" && args[1] == "remove") {
            check(args[2] == (failed == "peer1" ? "fffffffffffffffd" : "fffffffffffffffe")); ++removeCalls;
            Json remaining = Json::array(); for (const auto &entry : membership) if (entry.at("ID") != oldId) remaining.push_back(entry);
            membership = remaining;
            if (loseRemoveReply) { loseRemoveReply = false; throw std::runtime_error("Simulated lost remove reply"); }
            return Json::object();
        }
        if (args.size() == 5 && args[0] == "member" && args[1] == "add") {
            check(args[2] == failed && args[3] == "--peer-urls=https://" + replacementAddress + ":2380" && args[4] == "--learner");
            ++addCalls; membership.push_back({{"ID", learnerId}, {"name", ""}, {"peerURLs", Json::array({"https://" + replacementAddress + ":2380"})}, {"isLearner", true}});
            if (loseAddReply) { loseAddReply = false; throw std::runtime_error("Simulated lost add reply"); }
            return Json::object();
        }
        if (args == std::vector<std::string>{"member", "promote", "fffffffffffffffc"}) {
            ++promoteCalls;
            if (promoteCalls == 1) throw std::runtime_error("Learner has not caught up");
            for (auto &entry : membership) if (entry.at("ID") == learnerId) entry["isLearner"] = false;
            throw std::runtime_error("Simulated lost promotion reply");
        }
        throw std::runtime_error("Unexpected or unsafe quorum request");
    };
    ReplacementWitness witnessAgent(witness, [&] { return records; }, transaction, request);
    witnessAgent.tick();
    ReplacementDependencies dependencies;
    dependencies.now = [&] { return now; }; dependencies.roleStatus = rolePath;
    dependencies.available = [&](const auto &, const auto &, const auto &member) { return member == "witness" || oldOnline; };
    dependencies.identity = [&](const auto &address, const auto &code) { check(address == replacementAddress); return bootstrapRequest("127.0.0.1", code, "/identity", nullptr, targetEnrollment.port()); };
    dependencies.sourceSnapshot = [] { return Json{{"workspace", std::string(64, 'a')}, {"workspace_saved", std::string(64, 'c')}, {"hmi", std::string(64, 'b')}, {"account_source", {{"mode", "local"}, {"url", ""}}}}; };
    dependencies.restoreHmi = [&](const auto &id) {
        check(std::regex_match(id, std::regex("[0-9a-f]{32}"))); ++restoreCalls;
        check(fs::exists(target / "enrollment/replacement-hold.json"));
        check(!replacementRoleEligible(records, failed));
        if (restoreCalls == 1) throw std::runtime_error("Simulated HMI service interruption");
        return Json{{"ready", restoreCalls >= 3}, {"copied", 1}, {"total", 2}, {"revision", std::string(64, 'd')}};
    };
    dependencies.restoreWorkspace = [&](const auto &) {
        ++workspaceCalls; check(fs::exists(target / "enrollment/replacement-hold.json") && !replacementRoleEligible(records, failed));
        if (workspaceCalls == 1) throw std::runtime_error("Simulated interrupted Workspace response");
        return Json{{"ready", workspaceCalls >= 4}, {"revision", std::string(64, workspaceCalls == 2 ? 'f' : 'a')}};
    };
    dependencies.restoreAccounts = [&](const auto &) {
        ++accountCalls; check(!replacementRoleEligible(records, failed));
        if (accountCalls == 1) throw std::runtime_error("Simulated account transfer interruption");
        return Json{{"ready", true}, {"digest", std::string(64, 'e')}};
    };
    dependencies.verifyAdmission = [&](const auto &) {
        ++verifyCalls; check(!replacementRoleEligible(records, failed));
        return Json{{"ready", verifyCalls > 1}, {"accounts_changed", verifyCalls == 1}};
    };
    dependencies.enableAdmission = [&](const auto &) {
        ++enableCalls; check(!replacementRoleEligible(records, failed));
        fs::remove(target / "enrollment/replacement-hold.json");
        auto state = readJson(target / "enrollment/replacement-target.json"); state["phase"] = "role_enabled"; writeJson(target / "enrollment/replacement-target.json", state);
        if (enableCalls == 1) throw std::runtime_error("Lost role-controller startup reply");
        return Json{{"ready", true}, {"role_enabled", true}};
    };
    dependencies.finish = [&](const auto &) { if (++finishCalls == 1) throw std::runtime_error("Source HMI service is restarting"); return Json{{"ok", true}}; };
    dependencies.systemCommand = [&](const auto &args) { check(args == std::vector<std::string>{"systemctl", "restart", "opcbridge-lab-screen-sync.service"}); ++restartCalls; return CommandResult{0, ""}; };
    dependencies.enroll = [&](const auto &address, const auto &code, const auto &bundle) {
        check(address == replacementAddress && code == pairingCode); ++enrollCalls;
        const auto result = bootstrapRequest("127.0.0.1", code, "/replacement-enroll", bundle, targetEnrollment.port());
        for (auto &entry : membership) if (entry.at("ID") == learnerId) entry["name"] = failed;
        return result;
    };
    ReplacementCoordinator coordinator(source, base / "source-run", sourceEnrollment, dependencies, [&] { return records; }, transaction, request);
    const Json input{{"replacement_address", replacementAddress}, {"pairing_code", pairingCode}};
    auto bad = input; bad["pairing_code"] = pairingCode.substr(0, 65) + std::string(32, '0');
    rejected([&] { coordinator.preview(bad); });
    const auto preview = coordinator.preview(input).at("replacement");
    const Json operation{{"operation_id", preview.at("operation_id")}};
    coordinator.prepare(operation);
    rejected([&] { coordinator.execute(operation); });
    check(coordinator.status().at("replacement").at("phase") == "committed");
    check(fs::exists(source / "enrollment/replacement-running.json"));
    const auto publicPlan = coordinator.status().at("replacement");
    check(publicPlan.dump().find("PRIVATE KEY") == std::string::npos && publicPlan.dump().find("pairing_code") == std::string::npos);
    const auto privateState = readJson(source / "enrollment/replacement" / (preview.at("operation_id").get<std::string>() + ".json"));
    rejected([&] { targetEnrollment.install(privateState.at("bundle")); });
    check(!targetEnrollment.identity().at("enrolled").get<bool>());
    oldOnline = true; rejected([&] { coordinator.advance(operation); }); oldOnline = false;
    check(removeCalls == 0);
    records[activeRoleKey]["value"] = base64Encode(failed); rejected([&] { coordinator.advance(operation); }); records[activeRoleKey]["value"] = base64Encode(sourceMember);
    check(removeCalls == 0);
    coordinator.maintenance();
    check(coordinator.status().at("progress").at("state") == "paused");
    check(removeCalls == 1 && membership.size() == 2 && coordinator.status().at("replacement").at("phase") == "committed");
    coordinator.maintenance();
    check(removeCalls == 1 && coordinator.status().at("replacement").at("phase") == "awaiting_witness");
    const auto waiting = coordinator.advance(operation);
    check(waiting.at("message").get<std::string>().find("witness") != std::string::npos && restartCalls == 0);
    witnessAgent.tick(); check(witnessAcks == 1);
    witnessAgent.tick(); check(witnessAcks == 1);
    check(members(readJson(witness / "witness/etcd.json")).at(failed) == replacementAddress);
    struct stat mode{};
    check(stat((witness / "witness/etcd.json").c_str(), &mode) == 0 && mode.st_uid == witnessMode.st_uid && mode.st_gid == witnessMode.st_gid && (mode.st_mode & 0777) == 0640);
    coordinator.advance(operation);
    check(coordinator.status().at("replacement").at("phase") == "adding_learner" && restartCalls == 1);
    check(stat((source / "peer/etcd.json").c_str(), &mode) == 0 && mode.st_uid == sourceMode.st_uid && mode.st_gid == sourceMode.st_gid && (mode.st_mode & 0777) == 0640);
    auto sourceAfter = readJson(source / "peer/etcd.json"); sourceAfter["initial-cluster"] = sourceBefore.at("initial-cluster"); check(sourceAfter == sourceBefore);
    check(readJson(source / "enrollment/accounts.json").at("shared_login_verified") == false);
    auto retired = cert(publicPlan.at("manifest").at("retired_certificate"));
    auto replacement = cert(privateState.at("issued").at("certificate"));
    check(!enrolledCertificateAllowed(source / "peer", retired.get(), failed));
    check(enrolledCertificateAllowed(source / "peer", replacement.get(), failed));
    rejected([&] { coordinator.advance(operation); });
    check(addCalls == 1 && membership.size() == 3 && coordinator.status().at("replacement").at("phase") == "adding_learner");
    coordinator.advance(operation);
    check(addCalls == 1 && coordinator.status().at("replacement").at("phase") == "enrolling");
    rejected([&] { coordinator.advance(operation); });
    check(coordinator.status().at("replacement").at("phase") == "enrolling");
    check(fs::exists(target / "enrollment/replacement-hold.json"));
    {
        std::lock_guard<std::mutex> lock(commandMutex);
        for (const auto &args : targetCommands) check(args != std::vector<std::string>{"systemctl", "enable", "--now", "opcbridge-quorum@peer.service"});
    }
    guarded = true;
    const auto joined = coordinator.advance(operation);
    check(joined.at("replacement").at("phase") == "restoration_required" && joined.at("ready") == false);
    check(enrollCalls == 2 && removeCalls == 1 && addCalls == 1);
    check(readJson(target / "peer/etcd.json").at("initial-cluster-state") == "existing");
    check(RecoveryAuthority(target).available(readText(target / "peer/ca.crt")));
    check(readText(units / "opcbridge-redundancy-role.service.d/40-replacement-hold.conf").find("ConditionPathExists=!" + (target / "enrollment/replacement-hold.json").string()) != std::string::npos);
    check(readText(units / "opcbridge.service.d/30-redundancy-lab.conf").find("OPCBRIDGE_REDUNDANCY_AUTHORITY_FILE") != std::string::npos);
    check(fs::exists(target / "enrollment/replacement-hold.json"));
    {
        std::lock_guard<std::mutex> lock(commandMutex);
        for (const auto &args : targetCommands) {
            if (std::find(args.begin(), args.end(), "opcbridge-redundancy-role.service") != args.end()) check(args == std::vector<std::string>{"systemctl", "disable", "--now", "opcbridge-redundancy-role.service"});
        }
    }
    for (const auto &entry : membership) if (entry.at("ID") == learnerId) check(entry.at("isLearner") == true);
    check(readText(rolePath) == roleBefore && records.at(activeRoleKey).at("mod_revision") == authority && base64Decode(records.at(activeRoleKey).at("value")) == sourceMember);
    coordinator.maintenance(); check(enrollCalls == 2);
    check(coordinator.status().at("replacement").at("phase") == "promoting");
    coordinator.maintenance();
    check(promoteCalls == 1 && coordinator.status().at("progress").at("state") == "paused");
    coordinator.maintenance(); // Promotion succeeds, but its response is lost.
    check(promoteCalls == 2 && coordinator.status().at("replacement").at("phase") == "promoting");
    coordinator.maintenance();
    check(promoteCalls == 2 && coordinator.status().at("replacement").at("phase") == "restoring_hmi");
    witnessAgent.tick(); // Capability remains available after promotion.
    coordinator.maintenance();
    check(restoreCalls == 1 && coordinator.status().at("progress").at("state") == "paused");
    coordinator.maintenance();
    check(restoreCalls == 2 && coordinator.status().at("replacement").at("phase") == "restoring_hmi");
    coordinator.maintenance();
    check(restoreCalls == 3 && coordinator.status().at("replacement").at("phase") == "workspace_restoration_required");
    check(coordinator.status().at("replacement").at("restored_hmi_revision") == std::string(64, 'd'));
    coordinator.maintenance(); check(restoreCalls == 3);
    check(coordinator.status().at("replacement").at("phase") == "restoring_workspace");
    coordinator.maintenance(); check(workspaceCalls == 1 && coordinator.status().at("progress").at("state") == "paused");
    coordinator.maintenance(); check(workspaceCalls == 2 && coordinator.status().at("replacement").at("phase") == "restoring_workspace");
    coordinator.maintenance(); check(workspaceCalls == 3 && coordinator.status().at("replacement").at("phase") == "restoring_workspace");
    coordinator.maintenance(); check(workspaceCalls == 4 && coordinator.status().at("replacement").at("phase") == "accounts_restoration_required");
    check(coordinator.status().at("replacement").at("restored_workspace_revision") == std::string(64, 'a'));
    fs::remove(source / "enrollment/replacement-progress.json");
    coordinator.maintenance(); check(workspaceCalls == 4 && coordinator.status().at("replacement").at("phase") == "restoring_accounts");
    check(fs::exists(target / "enrollment/replacement-hold.json") && !replacementRoleEligible(records, failed));
    coordinator.maintenance(); check(accountCalls == 1 && coordinator.status().at("progress").at("state") == "paused");
    coordinator.maintenance(); check(accountCalls == 2 && coordinator.status().at("replacement").at("phase") == "verifying");
    coordinator.maintenance(); check(verifyCalls == 1 && coordinator.status().at("replacement").at("phase") == "restoring_accounts");
    coordinator.maintenance(); check(accountCalls == 3 && coordinator.status().at("replacement").at("phase") == "verifying");
    coordinator.maintenance(); check(verifyCalls == 2 && coordinator.status().at("replacement").at("phase") == "admitting");
    coordinator.maintenance(); check(enableCalls == 1 && coordinator.status().at("replacement").at("phase") == "admitting");
    check(!fs::exists(target / "enrollment/replacement-hold.json") && !replacementRoleEligible(records, failed));
    coordinator.maintenance(); check(enableCalls == 2 && coordinator.status().at("replacement").at("phase") == "completed");
    check(replacementRoleEligible(records, failed));
    coordinator.maintenance(); check(finishCalls == 1 && fs::exists(source / "enrollment/replacement-running.json"));
    coordinator.maintenance(); check(finishCalls == 2 && !fs::exists(source / "enrollment/replacement-running.json"));
    check(!fs::exists(source / "enrollment/replacement" / (preview.at("operation_id").get<std::string>() + ".json")));
    check(coordinator.status().at("progress").at("state") == "complete");
    // An old pairing request must not re-stop an admitted server.
    auto completed = readJson(target / "enrollment/replacement-target.json"); completed["phase"] = "completed"; writeJson(target / "enrollment/replacement-target.json", completed);
    std::size_t before;
    { std::lock_guard<std::mutex> lock(commandMutex); before = targetCommands.size(); }
    rejected([&] { bootstrapRequest("127.0.0.1", pairingCode, "/replacement-enroll", privateState.at("bundle"), targetEnrollment.port()); });
    { std::lock_guard<std::mutex> lock(commandMutex); check(before == targetCommands.size()); }
}
int main()
{
    fs::path temporary;
    try {
        auto pattern = (fs::temp_directory_path() / "opcbridge-execution-XXXXXX").string();
        std::vector<char> buffer(pattern.begin(), pattern.end()); buffer.push_back('\0');
        if (!mkdtemp(buffer.data())) throw std::runtime_error("Could not create test directory");
        temporary = buffer.data();
        initializeNativeCluster(temporary / "cluster", {"192.0.2.1", "192.0.2.2", "192.0.2.3"});
        for (const std::string source : {"peer1", "peer2"}) for (const bool same : {false, true}) scenario(temporary / (source + (same ? "-same" : "-new")), temporary / "cluster", source, same);
        fs::remove_all(temporary); std::cout << checks << " native replacement execution checks passed\n";
    } catch (const std::exception &error) { if (!temporary.empty()) fs::remove_all(temporary); std::cerr << error.what() << '\n'; return 1; }
}
