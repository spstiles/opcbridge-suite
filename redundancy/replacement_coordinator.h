#pragma once
#include "enrollment_service.h"
#include "native_etcd.h"
#include "switchover.h"
#include "replacement_witness.h"
#include "../opcbridge/identity_recovery_source.h"
#include <algorithm>

namespace opcbridge::redundancy {
struct ReplacementDependencies {
    std::function<Json(const std::string &, const std::string &)> identity = [](const auto &address, const auto &code) {
        return bootstrapRequest(address, code, "/identity");
    };
    std::function<bool(const fs::path &, const std::string &, const std::string &)> available = [](const auto &directory, const auto &address, const auto &member) {
        return quorumMemberAvailable(directory, address, member);
    };
    std::function<Json()> sourceSnapshot;
    std::function<Json(const std::string &)> restoreHmi;
    std::function<Json(const std::string &)> restoreWorkspace;
    std::function<Json(const std::string &)> restoreAccounts, verifyAdmission, enableAdmission, finish;
    std::function<Json(const std::string &, const std::string &, const Json &)> enroll = [](const auto &address, const auto &code, const auto &bundle) { return bootstrapRequest(address, code, "/replacement-enroll", bundle); };
    std::function<CommandResult(const std::vector<std::string> &)> systemCommand = [](const auto &arguments) { return command(arguments); };
    std::function<std::int64_t()> now = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    };
    fs::path roleStatus = "/run/opcbridge-redundancy-role/status.json";
};

// The privileged setup service owns execution and restart recovery. SCADA
// supplies review/confirmation; committed work continues without the browser.
class ReplacementCoordinator {
public:
    ReplacementCoordinator(fs::path root, fs::path runtime, EnrollmentService &enrollment,
                           ReplacementDependencies dependencies = {}, std::function<Json()> reader = {},
                           Transaction transaction = {}, NativeEtcd::Request requester = {})
        : root_(std::move(root)), runtime_(std::move(runtime)), enrollment_(enrollment), dependencies_(std::move(dependencies)),
          etcd_(root_ / "peer", std::move(reader), std::move(transaction), std::move(requester)) {}

    Json dispatch(const std::string &action, const Json &body)
    {
        if (action == "/replacement-preview") return preview(body);
        if (action == "/replacement-prepare") return prepare(body);
        if (action == "/replacement-status") return status();
        if (action == "/replacement-cancel") return cancel(body);
        if (action == "/replacement-execute") return execute(body);
        if (action == "/replacement-advance") return advance(body);
        throw std::invalid_argument("Unsupported replacement action.");
    }
    Json preview(const Json &body)
    {
        const auto records = etcd_.records();
        if (replacementPending(records)) throw std::invalid_argument("Finish or cancel the existing replacement before preparing another.");
        const auto evidence = inspect(body);
        const auto id = randomHex(16);
        Json proposed = evidence;
        proposed["operation_id"] = id;
        proposed["phase"] = "preview";
        proposed["created_ms"] = dependencies_.now();
        const auto directory = root_ / "enrollment/replacement";
        createPrivateDirectory(directory);
        // The pairing code never enters quorum, a public status or an error.
        for (const auto &entry : fs::directory_iterator(directory)) {
            if (!entry.is_regular_file() || entry.is_symlink() || !std::regex_match(entry.path().filename().string(), std::regex("[0-9a-f]{32}\\.json"))) continue;
            const auto old = readJson(entry.path());
            const auto age = dependencies_.now() - old.at("proposal").at("created_ms").get<std::int64_t>();
            if (age > 300000) fs::remove(entry.path());
        }
        writeJson(directory / (id + ".json"), {{"proposal", proposed}, {"pairing_code", body.at("pairing_code")}});
        return {{"ok", true}, {"replacement", proposed}};
    }
    Json prepare(const Json &body)
    {
        const auto id = operation(body);
        const auto records = etcd_.records();
        const auto previousRecord = records.value(replacementKey, Json::object());
        const auto previous = readWorkspacePlan(previousRecord);
        if (!previous.is_null() && previous.value("operation_id", "") == id) {
            if (previous.value("phase", "") != "prepared") throw std::invalid_argument("That replacement has already advanced. Refresh its status.");
            confirmAuthority(records, previous.at("source_member"), previous.at("authority_revision"));
            return {{"ok", true}, {"replacement", previous}};
        }
        if (replacementPending(records)) throw std::invalid_argument("Another replacement is already in progress.");
        const auto saved = readJson(root_ / "enrollment/replacement" / (id + ".json"));
        auto proposal = saved.at("proposal");
        if (proposal.at("operation_id") != id) throw std::invalid_argument("The replacement preview changed. Preview it again.");
        const auto age = dependencies_.now() - proposal.at("created_ms").get<std::int64_t>();
        if (age < 0 || age > 300000) throw std::invalid_argument("The replacement preview expired. Preview it again.");
        const auto current = inspect({{"replacement_address", proposal.at("replacement_address")},
            {"pairing_code", saved.at("pairing_code")}, {"failed_member", proposal.at("failed_member")}});
        auto original = proposal; original.erase("operation_id"); original.erase("phase"); original.erase("created_ms");
        if (current != original) throw std::invalid_argument("The server, membership or source configuration changed. Preview replacement again.");
        proposal["phase"] = "prepared";
        proposal["updated_ms"] = dependencies_.now();
        const auto fresh = etcd_.records();
        confirmAuthority(fresh, proposal.at("source_member"), proposal.at("authority_revision"));
        if (recordRevision(fresh.value(replacementKey, Json::object())) != recordRevision(previousRecord))
            throw std::runtime_error("The replacement changed during preparation. Refresh its status.");
        ensureNoOtherOperation(fresh);
        store(proposal, previousRecord, fresh);
        return {{"ok", true}, {"replacement", proposal}};
    }
    Json execute(const Json &body)
    {
        const auto id = operation(body);
        const auto records = etcd_.records();
        const auto previousRecord = records.value(replacementKey, Json::object());
        auto plan = readWorkspacePlan(previousRecord);
        if (plan.is_null() || plan.value("operation_id", "") != id) throw std::invalid_argument("Refresh replacement status before continuing.");
        if (plan.value("phase", "") != "prepared") return advance(body);
        const auto file = privateFile(id);
        auto saved = readJson(file);
        const auto current = inspect({{"replacement_address", plan.at("replacement_address")}, {"failed_member", plan.at("failed_member")}, {"pairing_code", saved.at("pairing_code")}});
        auto original = saved.at("proposal"); original.erase("operation_id"); original.erase("phase"); original.erase("created_ms");
        if (current != original) throw std::invalid_argument("The replacement preview changed before execution. Cancel and preview it again.");
        const auto ca = readText(root_ / "peer/ca.crt");
        if (!saved.contains("issued")) {
            const auto authority = RecoveryAuthority(root_).load(ca);
            saved["issued"] = RecoveryAuthority(root_).issue(plan.at("failed_member"), plan.at("replacement_address"), ca);
            auto addresses = members(readJson(root_ / "peer/etcd.json")); addresses[plan.at("failed_member").get<std::string>()] = plan.at("replacement_address");
            auto names = enrollment_.status().value("hostnames", addresses); names[plan.at("failed_member").get<std::string>()] = plan.at("replacement_hostname");
            const auto config = readJson(root_ / "peer/etcd.json");
            saved["manifest"] = {{"operation_id", id}, {"source_member", plan.at("source_member")}, {"replacement_member", plan.at("failed_member")},
                {"addresses", addresses}, {"hostnames", names}, {"shared_address", plan.at("shared_address")}, {"cluster_identity", sha256(ca)},
                {"initial_cluster_token", config.at("initial-cluster-token")}, {"member_certificates", saved.at("issued").at("recovery").at("member_certificates")},
                {"retired_certificate", authority.at("member_certificates").at(plan.at("failed_member").get<std::string>())}};
            auto targetConfig = config;
            targetConfig["name"] = plan.at("failed_member"); targetConfig["data-dir"] = "/var/lib/opcbridge-quorum/peer";
            targetConfig["initial-cluster"] = replacementCluster(addresses); targetConfig["initial-cluster-state"] = "existing";
            targetConfig["listen-peer-urls"] = "https://" + plan.at("replacement_address").get<std::string>() + ":2380";
            targetConfig["initial-advertise-peer-urls"] = targetConfig.at("listen-peer-urls");
            saved["bundle"] = {{"purpose", "replacement"}, {"member", plan.at("failed_member")}, {"replacement", saved.at("manifest")}, {"recovery", saved.at("issued").at("recovery")},
                {"files", {{"ca.crt", ca}, {"member.crt", saved.at("issued").at("certificate")}, {"member.key", saved.at("issued").at("private_key")}, {"etcd.json", targetConfig.dump()}}}};
            writeJson(file, saved);
        }
        plan["manifest"] = saved.at("manifest"); plan["manifest_revision"] = sha256(plan.at("manifest").dump());
        validateReplacementManifest(plan.at("manifest"), readJson(root_ / "peer/etcd.json"), ca, readText(root_ / "peer/member.crt"));
        plan["phase"] = "committed"; plan["updated_ms"] = dependencies_.now();
        // Write the local resume marker before committing. If the quorum request
        // times out, maintenance reads quorum to distinguish prepared/committed.
        writeJson(root_ / "enrollment/replacement-running.json", {{"operation_id", id}});
        const auto fresh = etcd_.records(); confirmAuthority(fresh, plan.at("source_member"), plan.at("authority_revision")); ensureNoOtherOperation(fresh);
        if (recordRevision(fresh.value(replacementKey, Json::object())) != recordRevision(previousRecord)) throw std::runtime_error("Replacement changed before execution.");
        store(plan, previousRecord, fresh);
        return {{"ok", true}, {"replacement", plan}};
    }
    Json advance(const Json &body)
    {
        const auto id = operation(body);
        auto records = etcd_.records(); auto previousRecord = records.value(replacementKey, Json::object());
        auto plan = readWorkspacePlan(previousRecord);
        if (plan.is_null() || plan.value("operation_id", "") != id) throw std::invalid_argument("The replacement operation changed.");
        const auto phase = plan.value("phase", "");
        if (phase == "prepared" || phase == "cancelled" || phase == "completed") return {{"ok", true}, {"replacement", plan}, {"ready", phase == "completed"}};
        if (phase != "committed" && phase != "awaiting_witness" && phase != "adding_learner" && phase != "enrolling" &&
            phase != "restoration_required" && phase != "promoting" && phase != "restoring_hmi" && phase != "workspace_restoration_required" && phase != "restoring_workspace" &&
            phase != "accounts_restoration_required" && phase != "restoring_accounts" && phase != "verifying" && phase != "admitting") throw std::invalid_argument("Unsupported replacement execution phase.");
        const auto own = readJson(root_ / "peer/etcd.json").at("name").get<std::string>();
        const auto role = currentRole(etcd_);
        if (role.owner != own || plan.at("source_member") != own) throw std::invalid_argument("Replacement must resume on the surviving active server.");
        confirmLocalRole(own, plan.at("shared_address")); confirmWitnessSupport(records);
        if (role.revision != plan.at("authority_revision")) {
            plan["authority_revision"] = role.revision; plan["updated_ms"] = dependencies_.now();
            store(plan, previousRecord, records); return {{"ok", true}, {"replacement", plan}};
        }
        const auto saved = readJson(privateFile(id));
        if (plan.at("manifest_revision") != sha256(saved.at("manifest").dump()) || plan.at("manifest") != saved.at("manifest")) throw std::invalid_argument("The private replacement manifest changed.");
        auto membership = etcd_.request({"member", "list"}).at("members");
        confirmSurvivors(plan, membership);
        const auto persist = [&](const std::string &next) {
            plan["phase"] = next; plan["updated_ms"] = dependencies_.now();
            const auto fresh = etcd_.records(); confirmAuthority(fresh, own, role.revision);
            if (recordRevision(fresh.value(replacementKey, Json::object())) != recordRevision(previousRecord)) throw std::runtime_error("Replacement progress changed. Refresh its status.");
            store(plan, previousRecord, fresh);
        };
        if (phase == "committed") {
            bool present = false;
            for (const auto &entry : membership) if (entry.at("ID") == plan.at("old_member_id")) present = true;
            if (present) {
                if (membership.size() != 3) throw std::invalid_argument("Unexpected quorum membership before retirement.");
                for (const auto &entry : membership) if (entry.at("ID") == plan.at("old_member_id")) {
                    if (entry.value("name", "") != plan.at("failed_member") || entry.value("isLearner", false) || entry.at("peerURLs") != Json::array({"https://" + plan.at("failed_address").get<std::string>() + ":2380"}))
                        throw std::invalid_argument("The failed member changed before retirement.");
                }
                bool online = false;
                try { online = dependencies_.available(root_ / "peer", plan.at("failed_address"), plan.at("failed_member")); } catch (const std::exception &) {}
                if (online) throw std::invalid_argument("The old server is online. Shut it down before retiring its membership.");
                etcd_.request({"member", "remove", quorumIdHex(plan.at("old_member_id"))});
                membership = etcd_.request({"member", "list"}).at("members"); confirmSurvivors(plan, membership);
            }
            if (membership.size() != 2) throw std::invalid_argument("The retired member could not be confirmed removed.");
            persist("awaiting_witness");
        } else if (phase == "awaiting_witness") {
            if (membership.size() != 2) throw std::invalid_argument("Unexpected quorum membership while awaiting the witness.");
            const auto ack = readWorkspacePlan(records.value(replacementWitnessAckKey, Json::object()));
            if (ack.is_null() || ack.value("phase", "") != "metadata_applied" || ack.value("operation_id", "") != id || ack.value("manifest_revision", "") != plan.at("manifest_revision"))
                return {{"ok", true}, {"replacement", plan}, {"message", "Waiting for the witness to apply replacement metadata."}};
            RecoveryAuthority(root_).installReplacement(saved.at("issued").at("recovery"), plan.at("failed_member"), plan.at("manifest").at("retired_certificate"), readText(root_ / "peer/ca.crt"));
            applyReplacementMetadata(root_, "peer", plan.at("manifest"));
            if (dependencies_.systemCommand({"systemctl", "restart", "opcbridge-lab-screen-sync.service"}).status) throw std::runtime_error("The peer support service could not reload replacement metadata.");
            persist("adding_learner");
        } else if (phase == "adding_learner") {
            if (membership.size() == 2) {
                etcd_.request({"member", "add", plan.at("failed_member"), "--peer-urls=https://" + plan.at("replacement_address").get<std::string>() + ":2380", "--learner"});
                membership = etcd_.request({"member", "list"}).at("members"); confirmSurvivors(plan, membership);
            }
            if (membership.size() != 3) throw std::invalid_argument("The replacement learner could not be confirmed.");
            Json newId = nullptr;
            for (const auto &entry : membership) if (entry.at("peerURLs") == Json::array({"https://" + plan.at("replacement_address").get<std::string>() + ":2380"}) && entry.value("isLearner", false) && entry.at("ID") != plan.at("old_member_id")) {
                if (!newId.is_null()) throw std::invalid_argument("Duplicate replacement learners.");
                newId = entry.at("ID");
            }
            if (newId.is_null()) throw std::invalid_argument("The new quorum member is not the intended learner.");
            plan["new_member_id"] = newId; persist("enrolling");
        } else if (phase == "enrolling") {
            bool learner = false;
            for (const auto &entry : membership) if (entry.at("ID") == plan.at("new_member_id") && entry.value("isLearner", false) && entry.at("peerURLs") == Json::array({"https://" + plan.at("replacement_address").get<std::string>() + ":2380"})) learner = true;
            if (!learner || membership.size() != 3) throw std::invalid_argument("The replacement learner membership changed.");
            const auto receipt = dependencies_.enroll(plan.at("replacement_address"), saved.at("pairing_code"), saved.at("bundle"));
            if (!receipt.value("ok", false) || receipt.value("phase", "") != "quorum_joining" || !receipt.value("role_held", false) || receipt.at("member") != plan.at("failed_member") || receipt.value("hostname", "") != plan.at("replacement_hostname"))
                throw std::runtime_error("The replacement did not confirm its guarded enrollment.");
            persist("restoration_required");
        } else if (phase == "restoration_required" || phase == "promoting" || phase == "restoring_hmi" || phase == "workspace_restoration_required" || phase == "restoring_workspace" ||
            phase == "accounts_restoration_required" || phase == "restoring_accounts" || phase == "verifying" || phase == "admitting") {
            if (membership.size() != 3) throw std::invalid_argument("Unexpected quorum membership before restoration.");
            Json replacement = nullptr;
            for (const auto &entry : membership) if (entry.at("ID") == plan.at("new_member_id") && entry.value("name", "") == plan.at("failed_member") &&
                entry.at("peerURLs") == Json::array({"https://" + plan.at("replacement_address").get<std::string>() + ":2380"})) replacement = entry;
            if (replacement.is_null()) throw std::invalid_argument("The guarded replacement member changed before restoration.");
            if (phase == "restoration_required") {
                if (!replacement.value("isLearner", false)) throw std::invalid_argument("The replacement was promoted outside its restoration operation.");
                persist("promoting");
            } else if (phase == "promoting") {
                // etcd refuses promotion until the learner has caught up. A lost
                // reply is reconciled from membership before attempting it again.
                if (replacement.value("isLearner", false)) {
                    etcd_.request({"member", "promote", quorumIdHex(plan.at("new_member_id"))});
                    return {{"ok", true}, {"replacement", plan}, {"ready", false}, {"message", "Confirming quorum promotion; the replacement role remains held."}};
                }
                persist("restoring_hmi");
            } else if (phase == "accounts_restoration_required") {
                persist("restoring_accounts");
            } else if (phase == "restoring_accounts" || phase == "verifying" || phase == "admitting") {
                const auto call = [&](const std::string &path, const auto &dependency) {
                    return dependency ? dependency(id) : requireSuccess(loopbackRequest(2382, "POST", path, {{"operation_id", id}, {"action", "status"}},
                        {{"X-OPCBridge-Enrollment", readText(runtime_ / "accounts-token")}}, 60));
                };
                if (phase == "restoring_accounts") {
                    const auto restored = call("/replacement-accounts-restore", dependencies_.restoreAccounts);
                    if (restored.value("ready", false)) {
                        const auto digest = restored.at("digest").get<std::string>();
                        if (!std::regex_match(digest, std::regex("[a-f0-9]{64}"))) throw std::runtime_error("The account revision is invalid.");
                        plan["restored_accounts_digest"] = digest; persist("verifying");
                    }
                } else {
                    const auto verified = phase == "verifying" ? call("/replacement-final-verify", dependencies_.verifyAdmission) : call("/replacement-final-enable", dependencies_.enableAdmission);
                    if (verified.value("ready", false)) {
                        if (phase == "admitting" && !verified.value("role_enabled", false)) throw std::runtime_error("The replacement role controller did not confirm readiness.");
                        persist(phase == "verifying" ? "admitting" : "completed");
                    } else if (verified.value("accounts_changed", false)) persist("restoring_accounts");
                    else throw std::runtime_error("The replacement data did not verify for admission.");
                }
            } else if (phase == "workspace_restoration_required") {
                if (replacement.value("isLearner", false)) throw std::invalid_argument("The replacement has not completed quorum promotion.");
                persist("restoring_workspace");
            } else if (phase == "restoring_workspace") {
                if (replacement.value("isLearner", false)) throw std::invalid_argument("The replacement has not completed quorum promotion.");
                const auto restored = dependencies_.restoreWorkspace ? dependencies_.restoreWorkspace(id) : requireSuccess(loopbackRequest(2382, "POST", "/replacement-workspace-restore",
                    {{"operation_id", id}}, {{"X-OPCBridge-Enrollment", readText(runtime_ / "accounts-token")}}, 55));
                if (restored.at("revision") != plan.at("source_revisions").at("workspace")) throw std::runtime_error("The restored Workspace revision does not match the prepared source.");
                if (restored.value("ready", false)) {
                    plan["restored_workspace_revision"] = restored.at("revision");
                    persist("accounts_restoration_required");
                } else return {{"ok", true}, {"replacement", plan}, {"ready", false}, {"message", "Waiting for the replacement Workspace to finish loading. Its role remains held."}};
            } else {
                if (replacement.value("isLearner", false)) throw std::invalid_argument("The replacement has not completed quorum promotion.");
                const auto restored = dependencies_.restoreHmi ? dependencies_.restoreHmi(id) : requireSuccess(loopbackRequest(2382, "POST", "/replacement-hmi-restore",
                    {{"operation_id", id}}, {{"X-OPCBridge-Enrollment", readText(runtime_ / "accounts-token")}}, 50));
                if (restored.value("ready", false)) {
                    const auto digest = restored.at("revision").get<std::string>();
                    if (!std::regex_match(digest, std::regex("[0-9a-f]{64}"))) throw std::runtime_error("The restored HMI revision is invalid.");
                    plan["restored_hmi_revision"] = digest;
                    persist("workspace_restoration_required");
                } else return {{"ok", true}, {"replacement", plan}, {"ready", false},
                    {"message", "Restoring HMI files: " + std::to_string(restored.at("copied").get<std::size_t>()) + " of " + std::to_string(restored.at("total").get<std::size_t>()) + ". The replacement role remains held."}};
            }
        }
        return {{"ok", true}, {"replacement", plan}, {"ready", plan.value("phase", "") == "completed"}};
    }
    void maintenance()
    {
        const auto marker = root_ / "enrollment/replacement-running.json";
        if (!fs::exists(marker)) return;
        const auto id = operation(readJson(marker));
        const auto current = status().at("replacement");
        if (current.is_null() || current.value("operation_id", "") != id) return;
        const auto phase = current.value("phase", "");
        if (phase == "prepared") return;
        if (phase == "completed") {
            try {
                if (dependencies_.finish) dependencies_.finish(id);
                else requireSuccess(loopbackRequest(2382, "POST", "/replacement-complete-cleanup", {{"operation_id", id}}, {{"X-OPCBridge-Enrollment", readText(runtime_ / "accounts-token")}}));
                progress(id, phase, "complete", "Replacement completed. Workspace, HMI files, user accounts and standby services are ready.");
                fs::remove(privateFile(id)); fs::remove(root_ / "enrollment/replacement" / (id + ".hmi.json"));
                syncDirectory(privateFile(id).parent_path()); fs::remove(marker); syncDirectory(marker.parent_path());
            } catch (const std::exception &) { progress(id, phase, "waiting", "Replacement is complete. Waiting for source HMI edit-lock cleanup."); }
            return;
        }
        if (phase == "cancelled") { fs::remove(marker); syncDirectory(marker.parent_path()); return; }
        try {
            const auto result = advance({{"operation_id", id}});
            const auto next = result.at("replacement").value("phase", phase);
            const bool waiting = next == "awaiting_witness";
            progress(id, next, waiting ? "waiting" : "running", next == "accounts_restoration_required"
                ? "Restoring user accounts and shared login support. The replacement operational role remains blocked."
                : next == "restoring_accounts" ? "Restoring the survivor's current user accounts."
                : next == "verifying" ? "Verifying Workspace, HMI files, accounts and shared-session services."
                : next == "admitting" ? "Starting the replacement role controller with I/O authority still blocked by quorum."
                : next == "completed" ? "Replacement completed. Releasing the source edit lock."
                : next == "workspace_restoration_required" ? "HMI files are restored. Preparing the applied Workspace transfer."
                : next == "restoration_required" ? "Enrollment is guarded. Preparing quorum promotion before restoring configuration."
                : next == "promoting" ? "Waiting for quorum catch-up and promotion. The replacement role remains held."
                : next == "awaiting_witness" ? "Waiting for the witness to apply replacement metadata."
                : next == "adding_learner" ? "Peer metadata is confirmed. Preparing the non-voting learner."
                : next == "enrolling" ? "Enrolling the replacement with its active role held."
                : result.value("message", std::string{}));
        } catch (const std::exception &) {
            const std::string message = phase == "committed" ? "Replacement paused before retirement could be confirmed. Check the old server and witness; retry will reconcile membership."
                : phase == "awaiting_witness" ? "Replacement paused while applying peer metadata. Check the survivor and witness support services."
                : phase == "adding_learner" ? "Replacement paused before the learner could be confirmed. Retry will reconcile membership."
                : phase == "promoting" ? "Waiting for the replacement quorum member to catch up. Its active role remains held."
                : phase == "restoring_hmi" ? "HMI restoration paused. Check both HMI services; retry resumes the same collection with the replacement role held."
                : phase == "restoring_workspace" || phase == "workspace_restoration_required" ? "Workspace restoration paused. Check both bridge services; retry resumes the committed installation with the replacement role held."
                : phase == "restoring_accounts" || phase == "accounts_restoration_required" ? "Account restoration paused. Cached accounts remain available; check both SCADA and bridge services."
                : phase == "verifying" || phase == "admitting" ? "Standby admission paused. Verify both services; quorum still blocks the replacement from I/O authority."
                : "Replacement has not confirmed guarded enrollment. Verify the new server is running; its active role remains held.";
            progress(id, phase, "paused", message);
        }
    }
    Json status() const
    {
        const auto records = etcd_.records();
        const auto plan = readWorkspacePlan(records.value(replacementKey, Json::object()));
        Json result{{"ok", true}, {"replacement", plan}};
        const auto file = root_ / "enrollment/replacement-progress.json";
        if (!plan.is_null() && fs::exists(file)) {
            try {
                const auto saved = readJson(file);
                if (saved.value("operation_id", "") == plan.at("operation_id") && saved.value("phase", "") == plan.value("phase", "")) result["progress"] = saved;
            } catch (const std::exception &) { /* Optional progress may be removed by cancellation. Quorum remains authoritative. */ }
        }
        return result;
    }
    Json cancel(const Json &body)
    {
        const auto id = operation(body);
        const auto records = etcd_.records();
        const auto previousRecord = records.value(replacementKey, Json::object());
        auto proposal = readWorkspacePlan(previousRecord);
        if (proposal.is_null() || proposal.value("operation_id", "") != id)
            throw std::invalid_argument("The replacement operation changed. Refresh its status.");
        if (proposal.value("phase", "") == "cancelled") {
            cleanup(id); return {{"ok", true}, {"replacement", proposal}};
        }
        if (proposal.value("phase", "") != "prepared") throw std::invalid_argument("Only an uncommitted replacement can be cancelled.");
        const auto member = readJson(root_ / "peer/etcd.json").at("name").get<std::string>();
        const auto role = currentRole(etcd_);
        confirmAuthority(records, member, role.revision);
        proposal["authority_revision"] = role.revision;
        proposal["cancelled_by"] = member;
        proposal["phase"] = "cancelled"; proposal["updated_ms"] = dependencies_.now();
        store(proposal, previousRecord, records);
        cleanup(id);
        return {{"ok", true}, {"replacement", proposal}};
    }
private:
    void progress(const std::string &id, const std::string &phase, const std::string &state, const std::string &message) const
    {
        const auto file = root_ / "enrollment/replacement-progress.json";
        Json value{{"operation_id", id}, {"phase", phase}, {"state", state}, {"message", message}};
        if (fs::exists(file)) {
            auto saved = readJson(file); saved.erase("updated_ms"); if (saved == value) return;
        }
        value["updated_ms"] = dependencies_.now(); writeJson(file, value);
    }
    fs::path privateFile(const std::string &id) const { return root_ / "enrollment/replacement" / (id + ".json"); }
    void confirmWitnessSupport(const Json &records) const
    {
        try {
            const auto record = records.at(replacementWitnessCapabilityKey);
            quorumIdHex(record.at("lease"));
            const auto support = readWorkspacePlan(record);
            if (support.at("protocol").get<int>() >= 2 && support.at("cluster_identity") == sha256(readText(root_ / "peer/ca.crt"))) return;
        } catch (const std::exception &) {}
        throw std::invalid_argument("The witness must be running the current replacement support. Update it and wait for its quorum confirmation.");
    }
    void confirmLocalRole(const std::string &member, const std::string &shared) const
    {
        const auto local = readJson(dependencies_.roleStatus);
        const auto age = dependencies_.now() - local.value("updated_ms", std::int64_t{0});
        if (age < 0 || age >= 12000 || !local.value("quorum_ok", false) || local.value("member", "") != member || local.value("active_node", "") != member || local.value("detail", "") != "Active" || local.value("shared_address", "") != shared)
            throw std::invalid_argument("Wait for a current confirmed active role before replacing a server.");
    }
    static void confirmSurvivors(const Json &plan, const Json &membership)
    {
        if (!membership.is_array()) throw std::invalid_argument("Invalid quorum membership.");
        std::set<std::string> ids;
        for (const auto &entry : membership) if (!ids.insert(quorumIdHex(entry.at("ID"))).second) throw std::invalid_argument("Duplicate quorum identities.");
        for (const auto &old : plan.at("quorum_members")) {
            if (old.at("name") == plan.at("failed_member")) continue;
            int found = 0;
            for (const auto &entry : membership) if (entry.at("ID") == old.at("id") && entry.at("peerURLs") == old.at("peer_urls") && entry.value("name", "") == old.at("name") && !entry.value("isLearner", false)) ++found;
            if (found != 1) throw std::invalid_argument("The surviving quorum membership changed.");
        }
    }
    void cleanup(const std::string &id) const
    {
        const auto file = root_ / "enrollment/replacement" / (id + ".json");
        if (fs::remove(file)) syncDirectory(file.parent_path());
        const auto marker = root_ / "enrollment/replacement-running.json";
        if (fs::exists(marker) && readJson(marker).value("operation_id", "") == id) { fs::remove(marker); syncDirectory(marker.parent_path()); }
        const auto progressFile = root_ / "enrollment/replacement-progress.json";
        if (fs::exists(progressFile) && readJson(progressFile).value("operation_id", "") == id) { fs::remove(progressFile); syncDirectory(progressFile.parent_path()); }
    }
    static std::string operation(const Json &body)
    {
        const auto id = body.at("operation_id").get<std::string>();
        if (!std::regex_match(id, std::regex("[0-9a-f]{32}"))) throw std::invalid_argument("Refresh the replacement operation before continuing.");
        return id;
    }
    static void confirmAuthority(const Json &records, const std::string &member, std::int64_t revision)
    {
        if (!ownsRevision(records.value(activeRoleKey, Json::object()), member, revision))
            throw std::runtime_error("The surviving server's active role changed. Preview replacement again.");
    }
    static void ensureNoOtherOperation(const Json &records)
    {
        if (controlPlanPending(records)) throw std::invalid_argument("Finish or cancel Flow and Automation installation before replacing a server.");
        for (const auto key : {planKey, "/opcbridge/lab/role/hmi-plan"}) {
            const auto plan = readWorkspacePlan(records.value(key, Json::object()));
            if (!plan.is_null() && (plan.value("phase", "") == "committed" || plan.value("phase", "") == "preparing"))
                throw std::invalid_argument("Finish the pending configuration operation before replacing a server.");
        }
        if (records.contains(handoffKey)) throw std::invalid_argument("Finish the planned switchover before replacing a server.");
    }
    Json snapshot() const
    {
        if (dependencies_.sourceSnapshot) return dependencies_.sourceSnapshot();
        return requireSuccess(loopbackRequest(2382, "GET", "/replacement-source-snapshot"));
    }
    Json inspect(const Json &body)
    {
        const auto state = enrollment_.status();
        if (!state.value("enrolled", false) || !state.contains("activation") || state.at("activation").value("phase", "") != "enabled")
            throw std::invalid_argument("Activate redundancy before replacing a server.");
        enrollment_.recovery("/recovery-status");
        if (!RecoveryAuthority(root_).available(readText(root_ / "peer/ca.crt")))
            throw std::invalid_argument("Recovery credentials are unavailable. The original signing server or a protected backup is required.");
        const auto config = readJson(root_ / "peer/etcd.json");
        const auto member = config.at("name").get<std::string>();
        const std::string other = member == "peer1" ? "peer2" : "peer1";
        if (body.contains("failed_member") && body.at("failed_member") != other)
            throw std::invalid_argument("Select the failed other server, not the surviving active server.");
        const auto hosts = members(config);
        const auto shared = ipv4(state.at("activation").at("shared_address").get<std::string>());
        const auto address = ipv4(body.at("replacement_address").get<std::string>());
        in_addr replacementIp{}; inet_pton(AF_INET, address.c_str(), &replacementIp);
        const auto replacementNumber = ntohl(replacementIp.s_addr);
        if ((replacementNumber >> 24) == 0 || (replacementNumber >> 24) == 127 || (replacementNumber >> 28) >= 14)
            throw std::invalid_argument("Use the replacement server's usable network address.");
        if (address == hosts.at(member) || address == hosts.at("witness") || address == shared)
            throw std::invalid_argument("The replacement must have its own server address, distinct from the survivor, witness and shared IP.");
        const auto code = body.at("pairing_code").get<std::string>();
        const auto fingerprint = parsePairingCode(code).first;
        const auto records = etcd_.records(); ensureNoOtherOperation(records);
        confirmWitnessSupport(records);
        const auto role = currentRole(etcd_);
        if (role.owner != member || role.revision <= 0) throw std::invalid_argument("Start replacement from the surviving active server.");
        const auto local = readJson(dependencies_.roleStatus);
        const auto age = dependencies_.now() - local.value("updated_ms", std::int64_t{0});
        if (age < 0 || age >= 12000 || !local.value("quorum_ok", false) || local.value("member", "") != member || local.value("active_node", "") != member || local.value("detail", "") != "Active" || local.value("shared_address", "") != shared)
            throw std::invalid_argument("Wait for a current confirmed active role before replacing a server.");
        bool witnessOnline = false;
        try { witnessOnline = dependencies_.available(root_ / "peer", hosts.at("witness"), "witness"); }
        catch (const std::exception &) {}
        if (!witnessOnline)
            throw std::invalid_argument("The witness must be online before a server can be replaced.");
        bool otherAlive = false;
        try { otherAlive = dependencies_.available(root_ / "peer", hosts.at(other), other); }
        catch (const std::exception &) { /* A stopped or unreachable failed member is expected. */ }
        if (otherAlive) throw std::invalid_argument("The other server is still online. Shut down the failed server before replacing it.");
        const auto identity = dependencies_.identity(address, code);
        if (identity.value("instance", "") != "peer" || identity.value("enrolled", true) || identity.value("replacement_protocol", 0) < 3)
            throw std::invalid_argument("Use a fresh OPCBridge server with the current replacement support installed.");
        const auto hostname = identity.at("hostname").get<std::string>();
        if (hostname.empty() || hostname.size() > 255 || std::any_of(hostname.begin(), hostname.end(), [](unsigned char c) { return c < 32 || c == 127; }))
            throw std::invalid_argument("The replacement did not return a valid hostname.");
        bool network = false;
        for (const auto &interface : identity.at("interfaces")) for (const auto &item : interface.value("addr_info", Json::array())) {
            if (item.value("local", "") != address) continue;
            const auto prefix = item.at("prefixlen").get<int>();
            if (prefix < 1 || prefix > 30) continue;
            in_addr ip{}; inet_pton(AF_INET, address.c_str(), &ip);
            const auto numeric = ntohl(ip.s_addr), mask = static_cast<std::uint32_t>(0xffffffffu << (32 - prefix));
            const auto base = numeric & mask;
            bool matches = true;
            for (const auto &host : {hosts.at(member).get<std::string>(), hosts.at("witness").get<std::string>(), shared, address}) {
                in_addr candidate{}; inet_pton(AF_INET, host.c_str(), &candidate);
                const auto number = ntohl(candidate.s_addr);
                matches = matches && (number & mask) == base && number != base && number != (base | ~mask);
            }
            network = network || matches;
        }
        if (!network) throw std::invalid_argument("The replacement must own its selected address and share a usable subnet with the survivor, witness and shared IP.");
        const auto list = etcd_.request({"member", "list"});
        if (!list.at("members").is_array()) throw std::invalid_argument("The quorum membership response is invalid.");
        Json membership = Json::array();
        std::set<std::string> memberIds;
        for (const auto &entry : list.at("members")) {
            const auto &id = entry.at("ID");
            // etcd member IDs are uint64 values. JSON's mixed signed/unsigned
            // comparison can treat IDs above INT64_MAX as negative.
            const bool validId = id.is_number_unsigned() ? id.get<std::uint64_t>() != 0 :
                id.is_number_integer() && id.get<std::int64_t>() > 0;
            if (!validId || !memberIds.insert(quorumIdHex(id)).second)
                throw std::invalid_argument("The quorum member identities could not be confirmed.");
            membership.push_back({{"id", entry.at("ID")}, {"name", entry.value("name", "")}, {"peer_urls", entry.at("peerURLs")}, {"learner", entry.value("isLearner", false)}});
        }
        std::sort(membership.begin(), membership.end(), [](const auto &a, const auto &b) { return a.at("name").template get<std::string>() < b.at("name").template get<std::string>(); });
        if (membership.size() != 3) throw std::invalid_argument("Review the current quorum membership before replacing a server.");
        Json oldId = nullptr;
        for (const auto &expected : {member, other, std::string("witness")}) {
            int found = 0;
            for (const auto &entry : membership) if (entry.at("name") == expected && entry.at("peer_urls") == Json::array({"https://" + hosts.at(expected).get<std::string>() + ":2380"}) && entry.at("learner") == false) {
                ++found; if (expected == other) oldId = entry.at("id");
            }
            if (found != 1) throw std::invalid_argument("The quorum membership does not match the enrolled servers.");
        }
        const auto source = snapshot();
        const auto names = state.value("hostnames", hosts);
        if (!source.contains("account_source")) throw std::invalid_argument("Update the surviving peer support service before replacing a server.");
        const auto accountSource = source.at("account_source");
        if (!recoverable_identity_source(accountSource.value("mode", ""), accountSource.value("url", ""), hosts.at(other), names.at(other)))
            throw std::invalid_argument("This server uses an external account directory. Replacement currently requires a local directory or cached accounts from the failed peer.");
        for (const auto &key : {"workspace", "hmi"}) if (!source.at(key).is_string() || !std::regex_match(source.at(key).get<std::string>(), std::regex("[0-9a-f]{64}")))
            throw std::invalid_argument("The source Workspace and HMI revisions could not be confirmed.");
        const auto fresh = etcd_.records(); confirmAuthority(fresh, member, role.revision);
        return {{"source_member", member}, {"source_hostname", names.at(member)}, {"source_address", hosts.at(member)},
            {"failed_member", other}, {"failed_hostname", names.at(other)}, {"failed_address", hosts.at(other)},
            {"replacement_address", address}, {"replacement_hostname", hostname}, {"replacement_fingerprint", fingerprint},
            {"witness_address", hosts.at("witness")}, {"shared_address", shared}, {"authority_revision", role.revision},
            {"old_member_id", oldId}, {"quorum_members", membership}, {"membership_revision", sha256(membership.dump())},
            {"cluster_identity", sha256(readText(root_ / "peer/ca.crt"))}, {"source_revisions", source}};
    }
    void store(const Json &proposal, const Json &previousRecord, const Json &records)
    {
        std::vector<std::string> compares{
            "mod(\"" + std::string(activeRoleKey) + "\") = \"" + std::to_string(proposal.at("authority_revision").get<std::int64_t>()) + "\"",
            "mod(\"" + std::string(replacementKey) + "\") = \"" + std::to_string(recordRevision(previousRecord)) + "\""};
        for (const auto key : {planKey, "/opcbridge/lab/role/hmi-plan", handoffKey, controlPlanKey}) compares.push_back("mod(\"" + std::string(key) + "\") = \"" + std::to_string(recordRevision(records.value(key, Json::object()))) + "\"");
        if (!etcd_.transaction(compares, {"put " + std::string(replacementKey) + " " + base64Encode(proposal.dump())}))
            throw std::runtime_error("The active role or configuration operation changed. Refresh replacement status.");
    }
    fs::path root_, runtime_;
    EnrollmentService &enrollment_;
    ReplacementDependencies dependencies_;
    NativeEtcd etcd_;
};
} // namespace opcbridge::redundancy
