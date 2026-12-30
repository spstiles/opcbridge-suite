#pragma once
#include "replacement_witness.h"
#include "native_http.h"

namespace opcbridge::redundancy {
inline std::string replacementSetupIdentity(const fs::path &root)
{
    const auto config = readJson(root / "peer/etcd.json");
    return sha256("{\"ca\": " + Json(readText(root / "peer/ca.crt")).dump() + ", \"members\": " + config.at("initial-cluster").dump() + ", \"token\": " + config.at("initial-cluster-token").dump() + "}");
}
struct ReplacementAdmissionDependencies {
    std::function<CommandResult(const std::vector<std::string> &)> systemCommand = [](const auto &args) { return command(args); };
    std::function<Json(const std::string &)> proof;
    std::function<bool()> sessionsReady = [] {
        const auto result = unixRequest("/run/opcbridge-redundancy-sessions/session.sock", "POST", "/session/" + randomHex(32), {{"operation", "read"}});
        return result.status == 404; // A missing random key, read successfully from quorum.
    };
    std::function<void()> wait = [] { std::this_thread::sleep_for(std::chrono::milliseconds(100)); };
    fs::path roleStatus = "/run/opcbridge-redundancy-role/status.json";
};
class ReplacementAdmission {
public:
    ReplacementAdmission(fs::path root, fs::path runtime, ReplacementAdmissionDependencies dependencies = {}, std::function<Json()> reader = {})
        : root_(std::move(root)), runtime_(std::move(runtime)), dependencies_(std::move(dependencies)), etcd_(root_ / "peer", std::move(reader)) {}
    Json step(const Json &body)
    {
        const auto id = body.at("operation_id").get<std::string>(), action = body.at("action").get<std::string>();
        if (!std::regex_match(id, std::regex("[a-f0-9]{32}")) || (action != "prepare" && action != "enable")) throw std::invalid_argument("Invalid replacement admission action.");
        const auto records = etcd_.records();
        const auto plan = readWorkspacePlan(records.value(replacementKey, Json::object()));
        const auto member = readJson(root_ / "peer/etcd.json").at("name").get<std::string>();
        const auto phase = plan.is_null() ? "" : plan.value("phase", "");
        if (plan.is_null() || plan.value("operation_id", "") != id || plan.value("failed_member", "") != member ||
            (phase != "verifying" && phase != "admitting") || (action == "enable" && phase != "admitting") ||
            !ownsRevision(records.value(activeRoleKey, Json::object()), plan.at("source_member"), plan.at("authority_revision")))
            throw std::invalid_argument("The replacement admission has no current source authority.");
        const auto journal = root_ / "enrollment/replacement-target.json", hold = root_ / "enrollment/replacement-hold.json";
        auto target = readJson(journal);
        if (target.value("operation_id", "") != id || (target.value("phase", "") != "quorum_joining" && target.value("phase", "") != "admission_prepared" &&
            target.value("phase", "") != "role_enabling" && target.value("phase", "") != "role_enabled")) throw std::invalid_argument("Unexpected replacement admission state.");
        if (fs::exists(hold)) { if (readJson(hold).value("operation_id", "") != id) throw std::invalid_argument("Another operation holds this server's role."); }
        else if (target.value("phase", "") != "role_enabling" && target.value("phase", "") != "role_enabled") throw std::invalid_argument("The replacement role hold is missing.");
        const auto proof = dependencies_.proof ? dependencies_.proof(id) : requireSuccess(loopbackRequest(2382, "POST", "/replacement-admission-proof",
            {{"operation_id", id}}, {{"X-OPCBridge-Enrollment", readText(runtime_ / "accounts-token")}}));
        if (!proof.value("ready", false) || proof.at("workspace") != plan.at("restored_workspace_revision") || proof.at("hmi") != plan.at("restored_hmi_revision") || proof.at("accounts") != plan.at("restored_accounts_digest"))
            throw std::runtime_error("The replacement data did not verify before admission.");
        run({"systemctl", "enable", "--now", "opcbridge-redundancy-sessions.service"});
        if (!dependencies_.sessionsReady()) throw std::runtime_error("The replacement shared-session broker is not ready.");
        const auto identity = replacementSetupIdentity(root_);
        writeJson(root_ / "enrollment/accounts.json", {{"cluster_identity", identity}, {"source", plan.at("source_member")},
            {"source_address", plan.at("source_address")}, {"shared_login_verified", true}});
        if (action == "prepare") {
            if (target.value("phase", "") == "quorum_joining") { target["phase"] = "admission_prepared"; writeJson(journal, target); }
            return {{"ok", true}, {"ready", true}, {"role_held", fs::exists(hold)}};
        }
        const auto fresh = etcd_.records();
        if (fresh.value(replacementKey, Json::object()) != records.value(replacementKey, Json::object()) ||
            !ownsRevision(fresh.value(activeRoleKey, Json::object()), plan.at("source_member"), plan.at("authority_revision"))) throw std::runtime_error("Admission authority changed before enabling the role.");
        std::smatch interface; const auto environment = readText(root_ / "role.env");
        if (!std::regex_search(environment, interface, std::regex("(?:^|\\n)OPCBRIDGE_SHARED_INTERFACE=([a-zA-Z0-9_.-]+)(?:\\n|$)"))) throw std::runtime_error("The shared-IP interface is unavailable.");
        writeJson(root_ / "enrollment/activation.json", {{"cluster_identity", identity}, {"shared_address", plan.at("shared_address")},
            {"interface", interface[1].str()}, {"member", member}, {"phase", "enabled"}});
        target["phase"] = "role_enabling"; writeJson(journal, target);
        if (fs::remove(hold)) syncDirectory(hold.parent_path());
        // The quorum plan still excludes this member from I/O authority. A
        // crash here cannot make it active; only the final source CAS admits it.
        run({"systemctl", "enable", "--now", "opcbridge-redundancy-role.service"});
        bool started = false;
        for (int attempt = 0; attempt < 50; ++attempt) {
            try {
                const auto role = readJson(dependencies_.roleStatus);
                const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
                const auto age = now - role.value("updated_ms", std::int64_t{0});
                if (role.value("member", "") == member && role.value("active_node", "") == plan.at("source_member") && role.value("quorum_ok", false) &&
                    role.value("detail", "") == "Waiting for replacement restoration" && age >= 0 && age < 5000) { started = true; break; }
            } catch (const std::exception &) {}
            dependencies_.wait();
        }
        if (!started) throw std::runtime_error("The replacement role controller has not confirmed its held state.");
        target["phase"] = "role_enabled"; writeJson(journal, target);
        return {{"ok", true}, {"ready", true}, {"role_enabled", true}};
    }
private:
    void run(const std::vector<std::string> &args) const { if (dependencies_.systemCommand(args).status) throw std::runtime_error("The replacement service admission step failed."); }
    fs::path root_, runtime_;
    ReplacementAdmissionDependencies dependencies_;
    NativeEtcd etcd_;
};
} // namespace opcbridge::redundancy
