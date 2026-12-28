#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "../../redundancy/setup_coordinator.h"
#include <iostream>

using namespace opcbridge::redundancy;
static int checks = 0;
void check(bool condition) { ++checks; if (!condition) throw std::runtime_error("Setup coordinator check failed: " + std::to_string(checks)); }
template<class Function> void rejected(Function function) { bool failed = false; try { function(); } catch (const std::exception &) { failed = true; } check(failed); }

int main()
{
    fs::path temporary;
    try {
        auto pattern = (fs::temp_directory_path() / "opcbridge-native-setup-XXXXXX").string();
        std::vector<char> buffer(pattern.begin(), pattern.end()); buffer.push_back('\0');
        if (!mkdtemp(buffer.data())) throw std::runtime_error("Cannot create test directory");
        temporary = buffer.data();
        initializeNativeCluster(temporary / "cluster", {"192.0.2.1", "192.0.2.2", "192.0.2.3"});
        const auto root = temporary / "state";
        createPrivateDirectory(root / "enrollment");
        fs::copy(temporary / "cluster/peer1", root / "peer", fs::copy_options::recursive);
        const Json originalPlan{{"addresses", Json::array({"192.0.2.1", "192.0.2.2", "192.0.2.3", "192.0.2.50"})},
            {"hostnames", {{"peer1", "lmde1"}, {"peer2", "lmde2"}, {"witness", "lmde3"}}}};
        writeJson(root / "enrollment/plan.json", originalPlan);
        EnrollmentDependencies enrollmentDependencies;
        enrollmentDependencies.quorum = [](const auto &) { return true; };
        enrollmentDependencies.startServices = [](const auto &) {};
        EnrollmentService enrollment(root, "peer", getgid(), enrollmentDependencies);
        std::vector<std::string> events;
        bool localConfigured = false, remoteConfigured = false, rejectLogin = false;
        SetupDependencies dependencies;
        dependencies.authorityLock = temporary / "authority.lock";
        dependencies.wait = [] {};
        dependencies.localAccounts = [&](const Json &body) {
            const auto action = body.at("action").get<std::string>(); events.push_back("local " + action);
            if (action == "summary") return Json{{"ok", true}, {"mode", localConfigured ? "central" : "local"}, {"central_url", localConfigured ? "192.0.2.2" : ""}, {"users", 2}};
            if (action == "configure") localConfigured = true;
            return Json{{"ok", true}, {"cookie", "OPCBRIDGE_ADMIN_TOKEN=r1-" + std::string(64, 'b')}};
        };
        dependencies.remote = [&](const std::string &path, const Json &body, int) {
            if (path != "/accounts-action") { events.push_back(path); return Json{{"ok", true}}; }
            const auto action = body.at("action").get<std::string>(); events.push_back("remote " + action);
            if (action == "summary") return Json{{"ok", true}, {"mode", remoteConfigured ? "central" : "local"}, {"central_url", remoteConfigured ? "192.0.2.1" : ""}, {"users", 3}};
            if (action == "configure") remoteConfigured = true;
            if (action == "verify" && rejectLogin) throw std::invalid_argument("Shared login rejected");
            return Json{{"ok", true}, {"cookie", "OPCBRIDGE_ADMIN_TOKEN=r1-" + std::string(64, 'b')}};
        };
        SetupCoordinator coordinator(root, temporary / "runtime", temporary / "units", enrollment, dependencies);
        writeJson(root / "enrollment/activation.json", {{"shared_address", "192.0.2.50"}, {"phase", "enabled"}});
        for (const auto source : {"peer1", "peer2"}) {
            localConfigured = remoteConfigured = false; events.clear();
            const auto result = coordinator.accounts({{"source", source}, {"username", "admin"}, {"password", "secret"}}, false);
            check(result.at("shared_login_verified") == true);
            check(source == std::string("peer1") ? remoteConfigured && !localConfigured : localConfigured && !remoteConfigured);
            const auto record = readJson(root / "enrollment/accounts.json");
            check(record.at("source") == source && record.at("shared_login_verified") == true);
            check(!record.contains("password") && !record.contains("cookie"));
            check(std::find(events.begin(), events.end(), "local verify") != events.end());
            check(std::find(events.begin(), events.end(), "remote verify") != events.end());
            check(std::find(events.begin(), events.end(), source == std::string("peer1") ? "local logout" : "remote logout") != events.end());
        }
        localConfigured = false; remoteConfigured = true; rejectLogin = true; events.clear();
        rejected([&] { coordinator.accounts({{"source", "peer1"}, {"username", "admin"}, {"password", "secret"}}, false); });
        check(!fs::exists(root / "enrollment/accounts.json"));
        check(std::find(events.begin(), events.end(), "local logout") != events.end());
        rejectLogin = false; events.clear();
        const auto recovered = coordinator.accounts({{"cookie", "OPCBRIDGE_ADMIN_TOKEN=r1-" + std::string(64, 'b')}}, true);
        check(recovered.at("accounts").at("shared_login_verified") == true);
        check(fs::exists(root / "enrollment/accounts.json"));
        check(std::find(events.begin(), events.end(), "local configure") == events.end() && std::find(events.begin(), events.end(), "remote configure") == events.end());
        auto invalid = Json{{"cluster_identity", "wrong-cluster"}, {"action", "complete"}, {"source", "peer1"}};
        rejected([&] { coordinator.accountAction(invalid); });
        invalid["cluster_identity"] = coordinator.clusterIdentity(); invalid["action"] = "configure";
        rejected([&] { coordinator.accountAction(invalid); });
        const auto config = readJson(root / "peer/etcd.json");
        const auto legacyMaterial = "{\"ca\": " + Json(readText(root / "peer/ca.crt")).dump() + ", \"members\": " + config.at("initial-cluster").dump() + ", \"token\": " + config.at("initial-cluster-token").dump() + "}";
        check(coordinator.clusterIdentity() == sha256(legacyMaterial));

        bool guarded = false, failGuard = false;
        dependencies.guard = [&] { return guarded; };
        dependencies.systemCommand = [&](const std::vector<std::string> &arguments) {
            std::string text; for (const auto &argument : arguments) text += (text.empty() ? "" : " ") + argument;
            events.push_back(text);
            if (arguments.front() == "ip") return CommandResult{0, Json::array({{{"ifname", "ens33"}, {"addr_info", Json::array({{{"local", "192.0.2.1"}, {"prefixlen", 24}}})}}}).dump()};
            if (text == "systemctl restart opcbridge.service" && !failGuard) guarded = true;
            return CommandResult{0, ""};
        };
        SetupCoordinator activation(root, temporary / "runtime", temporary / "units", enrollment, dependencies);
        for (const bool failure : {false, true}) {
            fs::remove(root / "enrollment/activation.json");
            writeJson(root / "enrollment/plan.json", originalPlan);
            writeJson(root / "enrollment/accounts.json", {{"cluster_identity", activation.clusterIdentity()}, {"source", "peer1"}, {"shared_login_verified", true}});
            guarded = false; failGuard = failure; events.clear();
            if (failure) rejected([&] { activation.activate({{"shared_address", "192.0.2.50"}}); });
            else check(activation.activate({{"shared_address", "192.0.2.50"}}).at("enabled") == true);
            const auto remoteStart = std::find(events.begin(), events.end(), "/activation-start");
            const auto localStart = std::find(events.begin(), events.end(), "systemctl enable --now opcbridge-redundancy-role.service");
            const auto localGuard = std::find(events.begin(), events.end(), "systemctl restart opcbridge.service");
            check(localGuard != events.end());
            if (failure) check(remoteStart == events.end() && localStart == events.end());
            else {
                check(remoteStart > localGuard && localStart > remoteStart && localStart < events.end());
                check(readJson(root / "enrollment/activation.json").at("phase") == "enabled");
                check(readText(root / "role.env").find("OPCBRIDGE_SHARED_IP=192.0.2.50") != std::string::npos);
            }
        }
        fs::remove_all(temporary);
        std::cout << checks << " native setup coordinator checks passed\n";
    } catch (const std::exception &error) {
        if (!temporary.empty()) fs::remove_all(temporary);
        std::cerr << error.what() << '\n'; return 1;
    }
}
