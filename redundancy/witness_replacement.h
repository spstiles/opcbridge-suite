#pragma once
#include "replacement_coordinator.h"

namespace opcbridge::redundancy {
struct WitnessReplacementDependencies {
    std::function<Json(const std::string &)> identity = [](const auto &address) { return bootstrapRequest(address, std::nullopt, "/identity"); };
    std::function<bool(const fs::path &, const std::string &, const std::string &)> available = [](const auto &directory, const auto &address, const auto &member) { return quorumMemberAvailable(directory, address, member); };
    std::function<Json(const fs::path &, const std::string &, const Json &)> peer = [](const auto &directory, const auto &address, const auto &body) {
        return requireSuccess(authenticatedPeerRequest(directory, address, "POST", "/witness-replacement-peer", body, {}, 30));
    };
    std::function<Json(const std::string &, const Json &)> enroll = [](const auto &address, const auto &body) { return bootstrapRequest(address, std::nullopt, "/witness-replacement-enroll", body); };
    std::function<CommandResult(const std::vector<std::string> &)> systemCommand = [](const auto &args) { return command(args); };
    std::function<std::int64_t()> now = [] { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); };
    fs::path roleStatus = "/run/opcbridge-redundancy-role/status.json";
};

// Uses the same quorum operation slot as server replacement, but never holds
// either peer's operational role or transfers Workspace/HMI/account contents.
class WitnessReplacement {
public:
    WitnessReplacement(fs::path root, EnrollmentService &enrollment, WitnessReplacementDependencies dependencies = {},
                       std::function<Json()> reader = {}, Transaction transaction = {}, NativeEtcd::Request requester = {})
        : root_(std::move(root)), enrollment_(enrollment), dependencies_(std::move(dependencies)),
          etcd_(root_ / "peer", std::move(reader), std::move(transaction), std::move(requester)) {}
    Json dispatch(const std::string &path, const Json &body)
    {
        if (path == "/witness-replacement-peer") return peerAction(body);
        if (path == "/witness-replacement-status") return status();
        if (path == "/witness-replacement-preview") return preview(body);
        if (path == "/witness-replacement-prepare") return prepare(body);
        if (path == "/witness-replacement-execute") return execute(body);
        if (path == "/witness-replacement-advance") return advance(body);
        if (path == "/witness-replacement-cancel") return cancel(body);
        throw std::invalid_argument("Unsupported witness replacement action.");
    }
    Json status() const {
        const auto plan = readWorkspacePlan(etcd_.records().value(replacementKey, Json::object()));
        Json result{{"ok", true}, {"replacement", plan}};
        const auto file = root_ / "enrollment/witness-replacement-progress.json";
        if (!plan.is_null() && fs::exists(file)) {
            const auto progress = readJson(file);
            if (progress.value("operation_id", "") == plan.at("operation_id") && progress.value("phase", "") == plan.at("phase")) result["progress"] = progress;
        }
        return result;
    }
    void maintenance() {
        const auto reload = root_ / "enrollment/witness-replacement-reload.json";
        if (fs::exists(reload)) {
            if (dependencies_.systemCommand({"systemctl", "--no-block", "try-restart", "opcbridge-lab-screen-sync.service"}).status)
                throw std::runtime_error("Could not reload witness metadata in peer support.");
            fs::remove(reload); syncDirectory(reload.parent_path());
        }
        const auto marker = root_ / "enrollment/witness-replacement-running.json";
        if (!fs::exists(marker)) return;
        const auto id = operation(readJson(marker));
        const auto records = etcd_.records(); auto plan = readWorkspacePlan(records.value(replacementKey, Json::object()));
        if (plan.is_null() || plan.value("kind", "") != "witness" || plan.value("operation_id", "") != id) return;
        const auto phase = plan.value("phase", "");
        if (phase == "completed" || phase == "cancelled") {
            // Keep completed progress visible; private keys and resume journals are no longer needed.
            fs::remove(privateFile(id)); fs::remove(metadataReceipt(id)); fs::remove(marker); syncDirectory(marker.parent_path()); return;
        }
        if (phase == "prepared" || currentRole(etcd_).owner != own()) return;
        try {
            const auto result = advance({{"operation_id", id}});
            plan = result.at("replacement");
            progress(plan, "running", result.value("message", message(plan.at("phase"))));
        } catch (const std::exception &error) {
            progress(plan, "paused", "Witness replacement paused: " + std::string(error.what()) + " Retry resumes this operation.");
        }
    }
private:
    std::string own() const { return readJson(root_ / "peer/etcd.json").at("name"); }
    static std::string operation(const Json &body) {
        const auto id = body.at("operation_id").get<std::string>();
        if (!std::regex_match(id, std::regex("[0-9a-f]{32}"))) throw std::invalid_argument("Refresh witness replacement status before continuing.");
        return id;
    }
    fs::path privateFile(const std::string &id) const { return root_ / "enrollment/witness-replacement" / (id + ".json"); }
    fs::path metadataReceipt(const std::string &id) const { return root_ / "enrollment/witness-replacement" / (id + ".metadata.json"); }
    static std::string message(const std::string &phase) {
        if (phase == "committed") return "Confirming retirement of the old witness.";
        if (phase == "witness_metadata") return "Updating witness membership on both OPCBridge servers.";
        if (phase == "witness_learner") return "Adding the replacement as a non-voting quorum learner.";
        if (phase == "witness_enrolling") return "Enrolling the replacement witness.";
        if (phase == "witness_promoting") return "Waiting for the replacement witness to catch up and join quorum.";
        if (phase == "witness_verifying") return "Confirming both servers and the replacement witness are available.";
        if (phase == "completed") return "Witness replacement completed. Both servers and the new witness are available.";
        return "Witness replacement is in progress.";
    }
    void progress(const Json &plan, const std::string &state, const std::string &text) const {
        writeJson(root_ / "enrollment/witness-replacement-progress.json", {{"operation_id", plan.at("operation_id")}, {"phase", plan.at("phase")},
            {"state", state}, {"message", text}, {"updated_ms", dependencies_.now()}});
    }
    static void noOtherOperation(const Json &records) {
        for (const auto key : {planKey, "/opcbridge/lab/role/hmi-plan"}) {
            const auto plan = readWorkspacePlan(records.value(key, Json::object()));
            if (!plan.is_null() && (plan.value("phase", "") == "committed" || plan.value("phase", "") == "preparing"))
                throw std::invalid_argument("Finish the configuration merge before replacing the witness.");
        }
        if (records.contains(handoffKey)) throw std::invalid_argument("Finish the planned switchover before replacing the witness.");
    }
    void active(const Json &records) const {
        const auto role = readJson(dependencies_.roleStatus);
        const auto age = dependencies_.now() - role.value("updated_ms", std::int64_t{0});
        if (currentRole(etcd_).owner != own() || age < 0 || age >= 12000 || !role.value("quorum_ok", false) ||
            role.value("member", "") != own() || role.value("active_node", "") != own() || role.value("detail", "") != "Active")
            throw std::invalid_argument("Wait for a current confirmed active server.");
        if (!ownsRevision(records.value(activeRoleKey, Json::object()), own(), currentRole(etcd_).revision)) throw std::runtime_error("The active role changed.");
    }
    void bothPeers() const {
        const auto hosts = members(readJson(root_ / "peer/etcd.json"));
        for (const auto member : {"peer1", "peer2"}) {
            bool available = false;
            try { available = dependencies_.available(root_ / "peer", hosts.at(member), member); } catch (const std::exception &) {}
            if (!available) throw std::invalid_argument("Both OPCBridge servers must be available before witness replacement can continue.");
        }
    }
    static void survivors(const Json &plan, const Json &membership) {
        if (!membership.is_array() || membership.size() < 2 || membership.size() > 3) throw std::invalid_argument("Unexpected quorum membership.");
        std::set<std::string> ids;
        for (const auto &entry : membership) if (!ids.insert(quorumIdHex(entry.at("ID"))).second) throw std::invalid_argument("Duplicate quorum identities.");
        for (const auto &old : plan.at("quorum_members")) {
            if (old.at("name") == "witness") continue;
            int found = 0;
            for (const auto &entry : membership) if (entry.at("ID") == old.at("ID") && entry.value("name", "") == old.at("name") &&
                entry.at("peerURLs") == old.at("peerURLs") && !entry.value("isLearner", false)) ++found;
            if (found != 1) throw std::invalid_argument("An OPCBridge server's quorum identity changed.");
        }
    }
    void store(Json plan, const Json &previous, const Json &records) {
        if (controlPlanPending(records)) throw std::runtime_error("Finish or cancel Flow and Automation installation before replacing the witness.");
        const auto role = currentRole(etcd_);
        if (role.owner != own() || !ownsRevision(records.value(activeRoleKey, Json::object()), own(), role.revision)) throw std::runtime_error("The active role changed.");
        plan["authority_revision"] = role.revision; plan["updated_ms"] = dependencies_.now();
        std::vector<std::string> compares{"mod(\"" + std::string(activeRoleKey) + "\") = \"" + std::to_string(role.revision) + "\"",
            "mod(\"" + std::string(replacementKey) + "\") = \"" + std::to_string(recordRevision(previous)) + "\""};
        for (const auto key : {planKey, "/opcbridge/lab/role/hmi-plan", handoffKey, controlPlanKey}) compares.push_back("mod(\"" + std::string(key) + "\") = \"" + std::to_string(recordRevision(records.value(key, Json::object()))) + "\"");
        if (!etcd_.transaction(compares, {"put " + std::string(replacementKey) + " " + base64Encode(plan.dump())})) throw std::runtime_error("Quorum or the replacement operation changed. Refresh its status.");
    }
    Json inspect(const Json &body) {
        const auto state = enrollment_.status();
        if (!state.value("enrolled", false) || !state.contains("activation") || state.at("activation").value("phase", "") != "enabled") throw std::invalid_argument("Enable redundancy before replacing the witness.");
        const auto records = etcd_.records(); active(records); noOtherOperation(records); bothPeers();
        enrollment_.recovery("/recovery-status");
        if (!RecoveryAuthority(root_).available(readText(root_ / "peer/ca.crt"))) throw std::invalid_argument("Protected recovery credentials are unavailable.");
        const auto hosts = members(readJson(root_ / "peer/etcd.json"));
        const auto address = ipv4(body.at("replacement_address").get<std::string>());
        in_addr ip{}; inet_pton(AF_INET, address.c_str(), &ip); const auto number = ntohl(ip.s_addr);
        if ((number >> 24) == 0 || (number >> 24) == 127 || (number >> 28) >= 14 || address == hosts.at("peer1") || address == hosts.at("peer2") || address == state.at("activation").at("shared_address"))
            throw std::invalid_argument("Use a witness address distinct from both servers and the shared IP.");
        bool oldOnline = false;
        try { oldOnline = dependencies_.available(root_ / "peer", hosts.at("witness"), "witness"); } catch (const std::exception &) {}
        if (oldOnline) throw std::invalid_argument("The current witness is still online. Shut it down before replacing it.");
        const auto identity = dependencies_.identity(address);
        if (identity.value("instance", "") != "witness" || identity.value("enrolled", true) || identity.value("witness_replacement_protocol", 0) < 1)
            throw std::invalid_argument("Install the current witness software on a fresh replacement first.");
        const auto hostname = identity.at("hostname").get<std::string>();
        if (hostname.empty() || hostname.size() > 255 || std::any_of(hostname.begin(), hostname.end(), [](unsigned char c) { return c < 32 || c == 127; })) throw std::invalid_argument("The replacement witness returned an invalid hostname.");
        auto membership = etcd_.request({"member", "list"}).at("members");
        if (!membership.is_array() || membership.size() != 3) throw std::invalid_argument("The enrolled quorum must have its expected three members.");
        std::sort(membership.begin(), membership.end(), [](const auto &a, const auto &b) { return a.at("name").template get<std::string>() < b.at("name").template get<std::string>(); });
        Json oldId = nullptr; std::set<std::string> ids;
        for (const auto member : {"peer1", "peer2", "witness"}) {
            int found = 0;
            for (const auto &entry : membership) if (entry.value("name", "") == member && entry.at("peerURLs") == Json::array({"https://" + hosts.at(member).get<std::string>() + ":2380"}) && !entry.value("isLearner", false)) {
                const auto &id = entry.at("ID");
                if (!(id.is_number_unsigned() ? id.get<std::uint64_t>() != 0 : id.is_number_integer() && id.get<std::int64_t>() > 0) || !ids.insert(quorumIdHex(id)).second) throw std::invalid_argument("The quorum member identities could not be confirmed.");
                ++found; if (std::string(member) == "witness") oldId = id;
            }
            if (found != 1) throw std::invalid_argument("The quorum does not match the enrolled members.");
        }
        const auto other = own() == "peer1" ? "peer2" : "peer1";
        const auto proof = dependencies_.peer(root_ / "peer", hosts.at(other), {{"action", "check"}});
        if (!proof.value("ready", false) || proof.value("member", "") != other) throw std::invalid_argument("Update the other OPCBridge server before replacing the witness.");
        const auto names = state.value("hostnames", hosts);
        return {{"kind", "witness"}, {"source_member", own()}, {"source_hostname", names.at(own())}, {"source_address", hosts.at(own())},
            {"failed_member", "witness"}, {"failed_hostname", names.at("witness")}, {"failed_address", hosts.at("witness")},
            {"replacement_address", address}, {"replacement_hostname", hostname}, {"shared_address", state.at("activation").at("shared_address")},
            {"old_member_id", oldId}, {"quorum_members", membership}};
    }
    Json preview(const Json &body) {
        if (replacementPending(etcd_.records())) throw std::invalid_argument("Finish or cancel the existing replacement first.");
        auto plan = inspect(body); plan["operation_id"] = randomHex(16); plan["phase"] = "preview"; plan["created_ms"] = dependencies_.now();
        const auto directory = root_ / "enrollment/witness-replacement";
        createPrivateDirectory(directory);
        for (const auto &entry : fs::directory_iterator(directory)) {
            if (!entry.is_regular_file() || entry.is_symlink() || !std::regex_match(entry.path().filename().string(), std::regex("[0-9a-f]{32}\\.json"))) continue;
            const auto saved = readJson(entry.path());
            if (!saved.contains("bundle") && dependencies_.now() - saved.at("proposal").at("created_ms").get<std::int64_t>() > 300000) fs::remove(entry.path());
        }
        writeJson(privateFile(plan.at("operation_id")), {{"proposal", plan}});
        return {{"ok", true}, {"replacement", plan}};
    }
    Json prepare(const Json &body) {
        const auto id = operation(body); const auto records = etcd_.records(); const auto prior = records.value(replacementKey, Json::object());
        const auto existing = readWorkspacePlan(prior);
        if (!existing.is_null() && existing.value("operation_id", "") == id && existing.value("phase", "") == "prepared") return {{"ok", true}, {"replacement", existing}};
        if (replacementPending(records)) throw std::invalid_argument("Another replacement is in progress.");
        auto plan = readJson(privateFile(id)).at("proposal");
        if (dependencies_.now() - plan.at("created_ms").get<std::int64_t>() < 0 || dependencies_.now() - plan.at("created_ms").get<std::int64_t>() > 300000) throw std::invalid_argument("Review the replacement again; its preview expired.");
        auto before = plan; before.erase("operation_id"); before.erase("phase"); before.erase("created_ms");
        if (inspect({{"replacement_address", plan.at("replacement_address")}}) != before) throw std::invalid_argument("The witness or quorum changed. Review replacement again.");
        plan["phase"] = "prepared"; store(plan, prior, records); return {{"ok", true}, {"replacement", plan}};
    }
    Json execute(const Json &body) {
        const auto id = operation(body); auto records = etcd_.records(); const auto prior = records.value(replacementKey, Json::object()); auto plan = readWorkspacePlan(prior);
        validatePlan(plan, id);
        if (plan.at("phase") != "prepared") return advance(body);
        auto saved = readJson(privateFile(id)); auto before = saved.at("proposal"); before.erase("operation_id"); before.erase("phase"); before.erase("created_ms");
        if (inspect({{"replacement_address", plan.at("replacement_address")}}) != before) throw std::invalid_argument("The replacement changed. Discard preparation and review again.");
        if (!saved.contains("bundle")) {
            const auto config = readJson(root_ / "peer/etcd.json"); const auto ca = readText(root_ / "peer/ca.crt");
            const auto authority = RecoveryAuthority(root_).load(ca); saved["issued"] = RecoveryAuthority(root_).issue("witness", plan.at("replacement_address"), ca);
            auto addresses = members(config); addresses["witness"] = plan.at("replacement_address");
            auto names = enrollment_.status().value("hostnames", addresses); names["witness"] = plan.at("replacement_hostname");
            saved["manifest"] = {{"operation_id", id}, {"source_member", own()}, {"replacement_member", "witness"}, {"addresses", addresses}, {"hostnames", names},
                {"shared_address", plan.at("shared_address")}, {"cluster_identity", sha256(ca)}, {"initial_cluster_token", config.at("initial-cluster-token")},
                {"member_certificates", saved.at("issued").at("recovery").at("member_certificates")}, {"retired_certificate", authority.at("member_certificates").at("witness")}};
            auto target = config; target["name"] = "witness"; target["data-dir"] = "/var/lib/opcbridge-quorum/witness";
            target["initial-cluster"] = replacementCluster(addresses); target["initial-cluster-state"] = "existing";
            target["listen-peer-urls"] = "https://" + plan.at("replacement_address").get<std::string>() + ":2380"; target["initial-advertise-peer-urls"] = target.at("listen-peer-urls");
            saved["bundle"] = {{"member", "witness"}, {"purpose", "witness-replacement"}, {"replacement", saved.at("manifest")}, {"files", {
                {"ca.crt", ca}, {"member.crt", saved.at("issued").at("certificate")}, {"member.key", saved.at("issued").at("private_key")}, {"etcd.json", target.dump()}}}};
            writeJson(privateFile(id), saved);
        }
        plan["manifest"] = saved.at("manifest"); plan["manifest_revision"] = sha256(saved.at("manifest").dump());
        // Mirror the private journal before retirement so either confirmed active
        // peer can resume after restart/failover. It never enters public quorum.
        const auto hosts = members(readJson(root_ / "peer/etcd.json")); const auto other = own() == "peer1" ? "peer2" : "peer1";
        dependencies_.peer(root_ / "peer", hosts.at(other), {{"action", "checkpoint"}, {"operation_id", id}, {"saved", saved}});
        writeJson(root_ / "enrollment/witness-replacement-running.json", {{"operation_id", id}});
        plan["phase"] = "committed"; active(records); noOtherOperation(records); store(plan, prior, records);
        return {{"ok", true}, {"replacement", plan}};
    }
    static void validatePlan(const Json &plan, const std::string &id) {
        if (plan.is_null() || plan.value("kind", "") != "witness" || plan.value("operation_id", "") != id || plan.value("failed_member", "") != "witness") throw std::invalid_argument("The witness replacement operation changed.");
    }
    Json advance(const Json &body) {
        const auto id = operation(body); const auto records = etcd_.records(); const auto prior = records.value(replacementKey, Json::object()); auto plan = readWorkspacePlan(prior); validatePlan(plan, id);
        const auto phase = plan.value("phase", "");
        if (phase == "prepared" || phase == "cancelled" || phase == "completed") return {{"ok", true}, {"replacement", plan}};
        active(records); noOtherOperation(records); bothPeers();
        const auto saved = readJson(privateFile(id));
        if (saved.at("manifest") != plan.at("manifest") || sha256(saved.at("manifest").dump()) != plan.at("manifest_revision")) throw std::invalid_argument("The persisted witness replacement changed.");
        auto membership = etcd_.request({"member", "list"}).at("members"); survivors(plan, membership);
        const auto next = [&](const std::string &value) {
            plan["phase"] = value; const auto fresh = etcd_.records(); active(fresh); noOtherOperation(fresh);
            if (recordRevision(fresh.value(replacementKey, Json::object())) != recordRevision(prior)) throw std::runtime_error("Replacement progress changed.");
            store(plan, prior, fresh); progress(plan, "running", message(value));
        };
        if (phase == "committed") {
            bool present = false;
            for (const auto &entry : membership) if (entry.at("ID") == plan.at("old_member_id")) {
                if (entry.value("name", "") != "witness" || entry.value("isLearner", false) || entry.at("peerURLs") != Json::array({"https://" + plan.at("failed_address").get<std::string>() + ":2380"})) throw std::invalid_argument("The old witness identity changed.");
                present = true;
            }
            if (present) {
                bool oldOnline = false;
                try { oldOnline = dependencies_.available(root_ / "peer", plan.at("failed_address"), "witness"); } catch (const std::exception &) {}
                if (oldOnline) throw std::invalid_argument("The old witness is online. Keep it powered off.");
                etcd_.request({"member", "remove", quorumIdHex(plan.at("old_member_id"))});
                membership = etcd_.request({"member", "list"}).at("members"); survivors(plan, membership);
            }
            if (membership.size() != 2) throw std::invalid_argument("Old witness retirement could not be confirmed.");
            next("witness_metadata");
        } else if (phase == "witness_metadata") {
            if (membership.size() != 2) throw std::invalid_argument("Unexpected members before witness metadata update.");
            applyLocal(saved);
            const auto hosts = members(readJson(root_ / "peer/etcd.json")); const auto other = own() == "peer1" ? "peer2" : "peer1";
            const auto receipt = dependencies_.peer(root_ / "peer", hosts.at(other), {{"action", "metadata"}, {"operation_id", id}});
            if (!receipt.value("ready", false) || receipt.value("manifest_revision", "") != plan.at("manifest_revision")) throw std::runtime_error("The other server has not confirmed witness metadata.");
            next("witness_learner");
        } else if (phase == "witness_learner") {
            if (membership.size() == 2) {
                etcd_.request({"member", "add", "witness", "--peer-urls=https://" + plan.at("replacement_address").get<std::string>() + ":2380", "--learner"});
                membership = etcd_.request({"member", "list"}).at("members"); survivors(plan, membership);
            }
            Json newId = nullptr;
            for (const auto &entry : membership) if (entry.value("isLearner", false) && entry.at("ID") != plan.at("old_member_id") && entry.at("peerURLs") == Json::array({"https://" + plan.at("replacement_address").get<std::string>() + ":2380"})) newId = entry.at("ID");
            if (membership.size() != 3 || newId.is_null()) throw std::invalid_argument("The intended witness learner could not be confirmed.");
            plan["new_member_id"] = newId; next("witness_enrolling");
        } else if (phase == "witness_enrolling") {
            confirmNew(plan, membership);
            const auto receipt = dependencies_.enroll(plan.at("replacement_address"), saved.at("bundle"));
            if (!receipt.value("ok", false) || receipt.value("member", "") != "witness" || receipt.value("operation_id", "") != id) throw std::runtime_error("The new witness did not confirm enrollment.");
            next("witness_promoting");
        } else if (phase == "witness_promoting") {
            const auto entry = confirmNew(plan, membership);
            if (entry.value("name", "") != "witness") throw std::runtime_error("Waiting for the witness to join.");
            if (entry.value("isLearner", false)) { etcd_.request({"member", "promote", quorumIdHex(plan.at("new_member_id"))}); }
            else next("witness_verifying");
        } else if (phase == "witness_verifying") {
            const auto member = confirmNew(plan, membership);
            // etcd omits the false protobuf JSON field for voting members.
            // Absence must agree with the other membership checks, not turn a
            // successfully promoted witness back into a learner here.
            if (member.value("isLearner", false) || member.value("name", "") != "witness" ||
                !dependencies_.available(root_ / "peer", plan.at("replacement_address"), "witness"))
                throw std::runtime_error("Waiting for the promoted witness to become available.");
            next("completed");
        } else throw std::invalid_argument("Unsupported witness replacement phase.");
        return {{"ok", true}, {"replacement", plan}, {"message", message(plan.at("phase"))}};
    }
    static Json confirmNew(const Json &plan, const Json &membership) {
        if (membership.size() != 3) throw std::invalid_argument("The replacement quorum membership changed.");
        for (const auto &entry : membership) if (entry.at("ID") == plan.at("new_member_id") && entry.at("ID") != plan.at("old_member_id") && entry.at("peerURLs") == Json::array({"https://" + plan.at("replacement_address").get<std::string>() + ":2380"})) return entry;
        throw std::invalid_argument("The new witness identity changed.");
    }
    void applyLocal(const Json &saved) {
        const auto &manifest = saved.at("manifest"); const auto id = operation(manifest);
        const auto digest = sha256(manifest.dump());
        if (fs::exists(metadataReceipt(id))) {
            if (readJson(metadataReceipt(id)).at("manifest_revision") != digest) throw std::invalid_argument("The installed witness metadata changed.");
            return;
        }
        RecoveryAuthority(root_).installReplacement(saved.at("issued").at("recovery"), "witness", manifest.at("retired_certificate"), readText(root_ / "peer/ca.crt"));
        applyReplacementMetadata(root_, "peer", manifest);
        // Persist a deferred reload before acknowledging metadata. A dropped
        // proxy response must not restart that same proxy again on every retry.
        writeJson(root_ / "enrollment/witness-replacement-reload.json", {{"operation_id", id}});
        writeJson(metadataReceipt(id), {{"manifest_revision", digest}});
    }
    Json peerAction(const Json &body) {
        const auto records = etcd_.records(); const auto role = currentRole(etcd_); const auto other = own() == "peer1" ? "peer2" : "peer1";
        if (role.owner != other) throw std::invalid_argument("Only the other confirmed active server may coordinate witness replacement.");
        bothPeers();
        if (body.value("action", "") == "check") {
            enrollment_.recovery("/recovery-status");
            if (!RecoveryAuthority(root_).available(readText(root_ / "peer/ca.crt"))) throw std::invalid_argument("The standby recovery credentials are unavailable.");
            const auto local = readJson(dependencies_.roleStatus);
            const auto age = dependencies_.now() - local.value("updated_ms", std::int64_t{0});
            if (age < 0 || age >= 12000 || !local.value("quorum_ok", false) || local.value("member", "") != own() || local.value("active_node", "") != other) throw std::invalid_argument("Wait for the other server's confirmed standby role.");
            return {{"ok", true}, {"ready", true}, {"member", own()}};
        }
        const auto id = operation(body); const auto plan = readWorkspacePlan(records.value(replacementKey, Json::object())); validatePlan(plan, id);
        if (body.value("action", "") == "checkpoint") {
            if (plan.at("phase") != "prepared") throw std::invalid_argument("The witness replacement is not prepared.");
            const auto &saved = body.at("saved"); const auto &manifest = saved.at("manifest");
            if (manifest.at("operation_id") != id || manifest.at("replacement_member") != "witness" || saved.at("proposal").at("operation_id") != id || manifest.at("source_member") != role.owner ||
                manifest.at("addresses").at("witness") != plan.at("replacement_address")) throw std::invalid_argument("The witness checkpoint does not match the prepared operation.");
            validateReplacementManifest(manifest, readJson(root_ / "peer/etcd.json"), readText(root_ / "peer/ca.crt"), readText(root_ / "peer/member.crt"));
            RecoveryAuthority::validate(saved.at("issued").at("recovery"), readText(root_ / "peer/ca.crt"));
            const auto currentRecovery = RecoveryAuthority(root_).load(readText(root_ / "peer/ca.crt"));
            const auto &incoming = saved.at("issued").at("recovery");
            if (currentRecovery.at("ca_private_key") != incoming.at("ca_private_key") || currentRecovery.at("member_certificates").at("witness") != manifest.at("retired_certificate"))
                throw std::invalid_argument("The standby recovery directory does not match this witness replacement.");
            for (const auto member : {"peer1", "peer2"}) if (currentRecovery.at("member_certificates").at(member) != incoming.at("member_certificates").at(member))
                throw std::invalid_argument("Witness replacement cannot change a peer certificate.");
            if (saved.at("issued").at("recovery").at("member_certificates") != manifest.at("member_certificates") || saved.at("bundle").at("replacement") != manifest) throw std::invalid_argument("The witness checkpoint credentials changed.");
            EnrollmentStore::validateCredentials("witness", saved.at("bundle"), true);
            createPrivateDirectory(root_ / "enrollment/witness-replacement");
            if (fs::exists(privateFile(id)) && readJson(privateFile(id)) != saved) throw std::invalid_argument("A different witness checkpoint already exists.");
            writeJson(privateFile(id), saved); writeJson(root_ / "enrollment/witness-replacement-running.json", {{"operation_id", id}});
            return {{"ok", true}, {"ready", true}};
        }
        if (body.value("action", "") == "metadata") {
            if (plan.at("phase") != "witness_metadata") throw std::invalid_argument("Witness metadata is not awaiting installation.");
            const auto saved = readJson(privateFile(id));
            if (saved.at("manifest") != plan.at("manifest") || sha256(saved.at("manifest").dump()) != plan.at("manifest_revision")) throw std::invalid_argument("The witness manifest changed.");
            const auto membership = etcd_.request({"member", "list"}).at("members"); survivors(plan, membership);
            if (membership.size() != 2) throw std::invalid_argument("The old witness has not been retired.");
            applyLocal(saved); return {{"ok", true}, {"ready", true}, {"manifest_revision", plan.at("manifest_revision")}};
        }
        throw std::invalid_argument("Unsupported witness peer action.");
    }
    Json cancel(const Json &body) {
        const auto id = operation(body); const auto records = etcd_.records(); const auto prior = records.value(replacementKey, Json::object()); auto plan = readWorkspacePlan(prior); validatePlan(plan, id);
        active(records);
        if (plan.at("phase") != "prepared") throw std::invalid_argument("Only uncommitted preparation can be discarded.");
        plan["phase"] = "cancelled"; store(plan, prior, records); fs::remove(privateFile(id)); return {{"ok", true}, {"replacement", plan}};
    }
    fs::path root_;
    EnrollmentService &enrollment_;
    WitnessReplacementDependencies dependencies_;
    NativeEtcd etcd_;
};
} // namespace opcbridge::redundancy
