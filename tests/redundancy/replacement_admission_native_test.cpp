#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "../../redundancy/replacement_admission.h"
#include <iostream>
using namespace opcbridge::redundancy;
static int checks = 0;
void check(bool value) { ++checks; if (!value) throw std::runtime_error("Admission check failed: " + std::to_string(checks)); }
template<class F> void reject(F fn) { bool failed = false; try { fn(); } catch (const std::exception &) { failed = true; } check(failed); }
int main() {
    const auto root = fs::temp_directory_path() / ("admission-" + randomHex(8));
    try {
        fs::create_directories(root / "peer"); fs::create_directories(root / "enrollment");
        const auto id = randomHex(16);
        writeJson(root / "peer/etcd.json", {{"name", "peer2"}, {"initial-cluster", "test-members"}, {"initial-cluster-token", "test-token"}});
        writeAtomic(root / "peer/ca.crt", "test-ca"); writeAtomic(root / "role.env", "OPCBRIDGE_SHARED_INTERFACE=ens33\n");
        writeJson(root / "enrollment/replacement-target.json", {{"operation_id", id}, {"phase", "quorum_joining"}, {"request_digest", "preserved"}});
        writeJson(root / "enrollment/replacement-hold.json", {{"operation_id", id}});
        Json plan{{"operation_id", id}, {"phase", "verifying"}, {"failed_member", "peer2"}, {"source_member", "peer1"}, {"authority_revision", 7},
            {"source_address", "192.0.2.1"}, {"shared_address", "192.0.2.50"}, {"restored_workspace_revision", "workspace"}, {"restored_hmi_revision", "hmi"}, {"restored_accounts_digest", "accounts"}};
        Json records{{activeRoleKey, {{"value", base64Encode("peer1")}, {"mod_revision", 7}}}};
        const auto refresh = [&] { records[replacementKey] = {{"value", base64Encode(base64Encode(plan.dump()))}, {"mod_revision", 8}}; }; refresh();
        bool data = false, sessions = false, failStart = true;
        int starts = 0;
        ReplacementAdmissionDependencies dependencies;
        dependencies.roleStatus = root / "role.json"; dependencies.wait = [] {};
        dependencies.proof = [&](const auto &operation) { check(operation == id); return Json{{"ready", data}, {"workspace", "workspace"}, {"hmi", "hmi"}, {"accounts", "accounts"}}; };
        dependencies.sessionsReady = [&] { return sessions; };
        dependencies.systemCommand = [&](const auto &args) {
            if (args.back() == "opcbridge-redundancy-role.service") {
                ++starts; check(!replacementRoleEligible(records, "peer2"));
                check(!fs::exists(root / "enrollment/replacement-hold.json"));
                if (failStart) return CommandResult{1, "failure"};
                const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
                writeJson(root / "role.json", {{"member", "peer2"}, {"active_node", "peer1"}, {"quorum_ok", true}, {"detail", "Waiting for replacement restoration"}, {"updated_ms", now}});
            }
            return CommandResult{0, ""};
        };
        ReplacementAdmission admission(root, root / "runtime", dependencies, [&] { return records; });
        const Json prepare{{"operation_id", id}, {"action", "prepare"}}, enable{{"operation_id", id}, {"action", "enable"}};
        reject([&] { admission.step(prepare); }); check(starts == 0);
        data = true; reject([&] { admission.step(prepare); }); check(fs::exists(root / "enrollment/replacement-hold.json"));
        sessions = true; check(admission.step(prepare).at("ready") == true);
        reject([&] { admission.step(enable); }); check(starts == 0);
        plan["phase"] = "admitting"; refresh();
        reject([&] { admission.step(enable); }); check(starts == 1 && !replacementRoleEligible(records, "peer2"));
        failStart = false;
        ReplacementAdmission resumed(root, root / "runtime", dependencies, [&] { return records; });
        check(resumed.step(enable).at("role_enabled") == true);
        check(readJson(root / "enrollment/replacement-target.json").at("phase") == "role_enabled");
        check(readJson(root / "enrollment/activation.json").at("phase") == "enabled");
        check(readJson(root / "enrollment/accounts.json").at("shared_login_verified") == true);
        check(!replacementRoleEligible(records, "peer2"));
        plan["phase"] = "completed"; refresh(); check(replacementRoleEligible(records, "peer2"));
        reject([&] { resumed.step(enable); });
        fs::remove_all(root); std::cout << checks << " native replacement admission checks passed\n";
    } catch (const std::exception &error) { fs::remove_all(root); std::cerr << error.what() << '\n'; return 1; }
}
