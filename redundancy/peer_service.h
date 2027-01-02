#pragma once
#include "setup_coordinator.h"
#include "native_etcd.h"
#include "switchover.h"
#include "hmi_sync.h"
#include "replacement_hmi.h"
#include "control_config.h"
#include "control_references.h"
#include "control_edit.h"
#include "control_quorum.h"
#include "control_runtime_protocol.h"
#include "control_participant.h"
#include <atomic>

namespace opcbridge::redundancy {
class PeerService {
public:
    PeerService(fs::path directory, fs::path controlSocket, int hmiPort = 3000, int corePort = 8080, std::function<Json()> records = {}, Transaction transaction = {}, NativeEtcd::Request requester = {})
        : directory_(std::move(directory)), controlSocket_(std::move(controlSocket)), etcd_(directory_, std::move(records), std::move(transaction), std::move(requester)), hmiPort_(hmiPort), corePort_(corePort)
    {
        const auto config = readJson(directory_ / "etcd.json");
        member_ = config.at("name");
        if (member_ != "peer1" && member_ != "peer2") throw std::invalid_argument("Run the peer service on OPCBridge peers only.");
        other_ = member_ == "peer1" ? "peer2" : "peer1";
        hosts_ = members(config);
        cluster_ = sha256(readText(directory_ / "ca.crt"));
        legacyHistory_ = fs::exists(directory_ / "screen-sync-revisions.json");
        if (legacyHistory_) legacyRevisions_ = readJson(directory_ / "screen-sync-revisions.json");
        if (!legacyRevisions_.is_object()) throw std::invalid_argument("Invalid saved screen synchronization state.");
        for (const auto &revision : legacyRevisions_) if (!revision.is_string()) throw std::invalid_argument("Invalid saved screen synchronization state.");
        if (hmiPort < 1 || hmiPort > 65535) throw std::invalid_argument("Invalid HMI port.");
        summary_ = makeSummary();
    }
    ~PeerService() { stop(); }

    void bind(int port = 2381, int statusPort = 2382)
    {
        remote_ = std::make_unique<httplib::SSLServer>((directory_ / "member.crt").c_str(), (directory_ / "member.key").c_str(), (directory_ / "ca.crt").c_str());
        local_ = std::make_unique<httplib::Server>();
        if (!remote_->is_valid()) throw std::runtime_error("Could not load the enrolled peer certificate.");
        SSL_CTX_set_min_proto_version(remote_->ssl_context(), TLS1_2_VERSION);
        SSL_CTX_set_verify(remote_->ssl_context(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
        const auto configure = [&](httplib::Server &server, bool remote) {
            server.set_read_timeout(110); server.set_write_timeout(110); server.set_payload_max_length(56 * 1024 * 1024);
            server.new_task_queue = [] { return new httplib::ThreadPool(8, 32); };
            const auto handler = [&, remote](const auto &request, auto &response) { handle(remote, request, response); };
            server.Get("/.*", handler); server.Post("/.*", handler);
        };
        configure(*remote_, true); configure(*local_, false);
        remotePort_ = port == 0 ? remote_->bind_to_any_port(hosts_.at(member_)) : remote_->bind_to_port(hosts_.at(member_), port) ? port : -1;
        statusPort_ = statusPort == 0 ? local_->bind_to_any_port("127.0.0.1") : local_->bind_to_port("127.0.0.1", statusPort) ? statusPort : -1;
        if (remotePort_ <= 0 || statusPort_ <= 0) throw std::runtime_error("Could not bind the peer services.");
    }
    int port() const { return remotePort_; }
    int statusPort() const { return statusPort_; }
    void setRoleStatusPath(const fs::path &path) { roleStatusPath_ = path; }
    void setPeerPort(int port) { if (port < 1 || port > 65535) throw std::invalid_argument("Invalid peer port."); peerPort_ = port; }
    void setScadaPort(int port) { if (port < 1 || port > 65535) throw std::invalid_argument("Invalid SCADA port."); scadaPort_ = port; }
    void setFlowPort(int port) { if (port < 1 || port > 65535) throw std::invalid_argument("Invalid Flow port."); flowPort_ = port; }
    void listen()
    {
        if (!remote_ || !local_) throw std::runtime_error("Peer service is not bound.");
        std::thread localThread([&] { local_->listen_after_bind(); });
        std::thread syncThread([&] { synchronize(); });
        std::thread healthThread([&] { monitorMembers(); });
        std::thread identityThread([&] { synchronizeAccounts(); });
        remote_->listen_after_bind();
        stop(); localThread.join(); syncThread.join(); healthThread.join(); identityThread.join();
    }
    void stop()
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        if (stopping_) return;
        stopping_ = true;
        if (remote_) remote_->stop();
        if (local_) local_->stop();
    }

private:
    HttpReply peer(const std::string &method, const std::string &path, const Json &body = nullptr,
                   const httplib::Headers &headers = {}, int timeout = 6) const
    { return authenticatedPeerRequest(directory_, hosts_.at(other_), method, path, body, headers, timeout, peerPort_); }
    Json localCore(const std::string &path) const { return requireSuccess(loopbackRequest(corePort_, "GET", path)); }
    Json catalog() const
    {
        const auto result = localCore("/workspace/config");
        if (result.value("ok", false) != true || result.value("complete", false) != true)
            throw std::runtime_error("The saved Workspace catalog is incomplete.");
        Json value{{"connections", result.at("connections")}, {"tags", result.at("tags")}};
        if (result.contains("applied_revision")) value["applied_revision"] = result.at("applied_revision");
        return value;
    }
    Json localWorkspaceStatus() const { return localCore("/redundancy/workspace-revision"); }
    Json localWorkspaceDigest() const
    { try { return localWorkspaceStatus().at("digest"); } catch (const std::exception &) { return nullptr; } }
    static std::string filePath(const std::string &path)
    { return "/api/screens/file?path=" + urlEncode(path); }
    static std::string screenContent(const Json &payload, const std::string &path)
    {
        if (payload.at("path") != path || !payload.at("raw").is_string()) throw std::invalid_argument("Unexpected screen response.");
        return payload.at("raw");
    }
    Json inventory() const
    {
        const auto listed = requireSuccess(loopbackRequest(hmiPort_, "GET", "/api/screens"));
        Json result = Json::object();
        for (const auto &entry : listed.at("screens")) {
            const auto path = entry.at("path").get<std::string>();
            result[path] = sha256(screenContent(requireSuccess(loopbackRequest(hmiPort_, "GET", filePath(path))), path));
        }
        return result;
    }
    Json localDigest(const std::string &path) const
    {
        const auto result = loopbackRequest(hmiPort_, "GET", filePath(path));
        if (result.status == 404) return nullptr;
        return sha256(screenContent(requireSuccess(result), path));
    }
    static Json makeSummary(bool quorum = false, const ActiveRole &role = {}, const Json &reachable = false,
                            const std::string &state = "unknown", std::int64_t lastSync = 0, const std::string &workspace = "unknown")
    {
        return {{"quorum_ok", quorum}, {"active_node", role.owner}, {"revision", role.owner.empty() ? Json(nullptr) : Json(role.revision)},
            {"standby_reachable", reachable}, {"screen_sync_state", state}, {"last_sync_time_ms", lastSync}, {"workspace_applied_state", workspace}};
    }
    void publish(const Json &value)
    { std::lock_guard<std::mutex> lock(summaryMutex_); summary_ = value; sampled_ = std::chrono::steady_clock::now(); }
    Json summary() const
    {
        std::lock_guard<std::mutex> lock(summaryMutex_);
        auto result = std::chrono::steady_clock::now() - sampled_ > std::chrono::seconds(15) ? makeSummary() : summary_;
        result["quorum_members"] = std::chrono::steady_clock::now() - membersSampled_ < std::chrono::seconds(25) ? memberHealth_ : Json(nullptr);
        const bool fresh = std::chrono::steady_clock::now() - readinessSampled_ < std::chrono::seconds(25) &&
            readiness_.value("active_node", Json(nullptr)) == result["active_node"] && readiness_.value("revision", Json(nullptr)) == result["revision"];
        const bool pending = switchResult_.is_object() && switchResult_.value("phase", "") == "requested";
        result["standby_ready"] = fresh && !pending && result.value("quorum_ok", false) && readiness_.value("ready", false);
        result["standby_not_ready_reason"] = !result.value("quorum_ok", false) ? "Quorum is not confirmed." :
            result.value("active_node", std::string{}).empty() ? "No confirmed active server." :
            pending ? "A switchover request is already in progress." :
            fresh ? readiness_.value("reason", "Standby readiness is unavailable.") : "Waiting for a current standby readiness check.";
        result["switchover"] = switchResult_;
        Json names = Json::object();
        try { names = readJson(directory_.parent_path() / "member-names.json"); } catch (const std::exception &) {}
        const auto active = result.value("active_node", std::string{});
        result["active_hostname"] = names.value(active, hosts_.contains(active) ? hosts_.at(active).get<std::string>() : std::string{});
        const auto standby = active == "peer1" ? "peer2" : active == "peer2" ? "peer1" : "";
        result["standby_hostname"] = names.value(standby, hosts_.contains(standby) ? hosts_.at(standby).get<std::string>() : std::string{});
        return result;
    }
    static std::string workspaceState(const Json &local, const Json &remote)
    {
        static const std::regex digest("[0-9a-f]{64}");
        if (!local.is_string() || !remote.is_string() || !std::regex_match(local.get<std::string>(), digest) || !std::regex_match(remote.get<std::string>(), digest)) return "unknown";
        return local == remote ? "matches" : "differs";
    }
    void authorizeWorkspace(const httplib::Request &request, const std::string &permission = "opcbridge.edit_config") const
    {
        const auto cookie = request.get_header_value("Cookie");
        if (!std::regex_match(cookie, std::regex("OPCBRIDGE_ADMIN_TOKEN=r1-[0-9a-f]{64}")))
            throw ServiceError(403, "Sign in again through the shared IP.");
        const auto result = requireSuccess(loopbackRequest(corePort_, "GET", "/auth/status", nullptr, {{"Cookie", cookie}}, 5));
        const auto user = result.value("user", Json(nullptr));
        if (!result.value("user_logged_in", false) || !user.is_object() || !user.contains("permissions"))
            throw ServiceError(403, permission == "hmi.edit_screens" ? "HMI editing permission is required." : "Workspace editing permission is required.");
        const auto &permissions = user.at("permissions");
        if (std::find(permissions.begin(), permissions.end(), Json(permission)) == permissions.end())
            throw ServiceError(403, permission == "hmi.edit_screens" ? "HMI editing permission is required." : "Workspace editing permission is required.");
    }
    Json plan(const Json &intent = nullptr, const std::string &action = "prepare") const
    {
        const auto records = etcd_.records();
        const Transaction transaction = [&](const auto &compares, const auto &writes) { return etcd_.transaction(compares, writes); };
        if (intent.is_null()) return readWorkspacePlan(records.value(planKey, Json::object()));
        if (action == "complete") return completeWorkspacePlan(intent.at("operation_id"), records, transaction);
        if (action == "commit") {
            const auto current = readWorkspacePlan(records.value(planKey, Json::object()));
            if (current.is_null() || current.at("operation_id") != intent.at("operation_id")) throw std::runtime_error("The Workspace proposal changed.");
            return commitWorkspacePlan(current, member_, activeRoleKey, records, transaction);
        }
        return recordWorkspacePlan(intent, member_, activeRoleKey, records, transaction);
    }
    void workspacePlanRequest(const httplib::Request &request, httplib::Response &response)
    {
        authorizeWorkspace(request);
        if (request.path == "/workspace-authority") {
            const auto role = currentRole(etcd_);
            if (role.owner != member_) throw std::runtime_error("Open SCADA on the active peer before preparing this change.");
            jsonReply(response, {{"ok", true}, {"cluster_identity", cluster_}, {"revision", role.revision}}); return;
        }
        if (request.method == "GET") { jsonReply(response, {{"ok", true}, {"peer", member_}, {"plan", plan()}}); return; }
        if (request.body.size() > 4096) throw std::invalid_argument("Invalid Workspace plan size.");
        const auto intent = Json::parse(request.body);
        if (intent.at("cluster_identity") != cluster_) throw std::invalid_argument("The Workspace plan targets a different cluster.");
        if (request.path == "/workspace-complete") {
            const auto current = plan();
            if (current.is_null() || current.at("operation_id") != intent.at("operation_id") ||
                (current.at("phase") != "committed" && current.at("phase") != "applied")) throw std::runtime_error("The committed Workspace operation changed.");
            if (current.at("phase") == "committed") {
                for (const auto &status : {localWorkspaceStatus(), requireSuccess(peer("GET", "/workspace-revision", nullptr, {}, 2))})
                    if (!status.value("ready_for_takeover", false) || status.at("digest") != current.at("candidate_revision")) {
                        jsonReply(response, {{"ok", true}, {"pending", true}}, 202); return;
                    }
            }
        }
        const auto action = request.path == "/workspace-commit" ? "commit" : request.path == "/workspace-complete" ? "complete" : "prepare";
        jsonReply(response, {{"ok", true}, {"plan", plan(intent, action)}});
    }
    void workspaceApply(const httplib::Request &request, httplib::Response &response, bool remote)
    {
        const auto cookie = request.get_header_value("Cookie");
        if (!std::regex_match(cookie, std::regex("OPCBRIDGE_ADMIN_TOKEN=r1-[0-9a-f]{64}"))) throw ServiceError(403, "Sign in again through the shared IP.");
        const auto body = Json::parse(request.body);
        const auto target = body.at("target_peer").get<std::string>();
        if (body.at("cluster_identity") != cluster_ || (target != member_ && target != other_))
            throw std::invalid_argument("The import targets a different cluster.");
        HttpReply result;
        if (target == member_) {
            currentRole(etcd_); // Requires a successful linearizable quorum read, even on standby.
            result = loopbackRequest(corePort_, "POST", "/redundancy" + request.path, body, {{"Cookie", cookie}}, 40);
        } else if (!remote) result = peer("POST", request.path, body, {{"Cookie", cookie}}, 45);
        else throw std::invalid_argument("The import targets a different peer.");
        jsonReply(response, result.body, result.status);
    }
    Json hmiSyncCatalog() const { return hmiLocal("sync-catalog"); }
    static Json syncEpoch(const ActiveRole &role) { return {{"active_node", role.owner}, {"revision", role.revision}}; }
    void migrateHmiHistory(const ActiveRole &role)
    {
        if (!legacyHistory_) return;
        Json files = Json::object();
        for (const auto &entry : legacyRevisions_.items()) files["screens/" + entry.key()] = entry.value();
        hmiLocal("sync-import", {{"files", files}, {"epoch", syncEpoch(role)}});
        fs::remove(directory_ / "screen-sync-revisions.json");
        legacyRevisions_ = Json::object(); legacyHistory_ = false;
    }
    void hmiSyncAuthority(const httplib::Request &request, httplib::Response &response) const
    {
        if (!constantEqual(request.get_header_value("X-OPCBridge-Redundancy-Token"), readText(controlSocket_.parent_path() / "accounts-token")))
            throw ServiceError(403, "Local synchronization authorization is required.");
        const auto body = Json::parse(request.body), plan = hmiPlan();
        const auto role = currentRole(etcd_);
        if (role.owner.empty() || role.owner != body.at("active_node") || role.revision != body.at("revision") ||
            (!body.value("allow_active", false) && role.owner != other_) ||
            (!plan.is_null() && (plan.value("phase", "") == "preparing" || plan.value("phase", "") == "committed")))
            throw ServiceError(409, "HMI synchronization authority changed or setup merging is in progress.");
        jsonReply(response, {{"ok", true}});
    }
    void hmiSyncSource(const httplib::Request &request, httplib::Response &response) const
    {
        const auto role = currentRole(etcd_);
        if (role.owner != member_) throw ServiceError(409, "This server is not the confirmed active HMI source.");
        if (hmiMergePendingReadOnly()) throw ServiceError(409, "HMI setup merging is in progress.");
        Json payload;
        if (request.path == "/hmi-sync-catalog") { payload = hmiSyncCatalog(); payload.erase("sync_base"); }
        else payload = hmiLocal("file?path=" + urlEncode(request.get_param_value("path")) + "&digest=" + urlEncode(request.get_param_value("digest")));
        if (currentRole(etcd_) != role) throw ServiceError(409, "The active HMI source changed.");
        jsonReply(response, {{"hmi_sync_protocol", 2}, {"revision", role.revision}, {"data", payload}, {"workspace_digest", localWorkspaceDigest()}});
    }
    bool hmiMergePendingReadOnly() const
    {
        const auto plan = hmiPlan();
        return !plan.is_null() && (plan.value("phase", "") == "preparing" || plan.value("phase", "") == "committed");
    }
    Json synchronizeHmi(const ActiveRole &role, std::int64_t &lastSync, Json &lastMatching)
    {
        const auto payload = hmiRemote("/hmi-sync-catalog", nullptr, "");
        if (payload.value("hmi_sync_protocol", 0) != 2 || payload.at("revision") != role.revision) throw std::runtime_error("HMI synchronization requires the current services on both servers.");
        const auto source = payload.at("data"), local = hmiSyncCatalog();
        const auto baseline = local.at("sync_base");
        bool conflict = false;
        const auto epoch = syncEpoch(role);
        const auto paths = hmiSyncPaths(local.at("files"), source.at("files"), baseline.at("files"));
        const auto synchronizeFile = [&](const std::string &key) {
            const auto existing = local.at("files").value(key, Json(nullptr));
            const auto desired = source.at("files").value(key, Json(nullptr));
            const bool known = baseline.at("files").contains(key);
            const auto change = hmiSyncDecision(known, baseline.at("files").value(key, Json(nullptr)), existing, desired);
            if (change == "match") return;
            if (change == "conflict") { conflict = true; return; }
            publish(makeSummary(true, role, true, conflict ? "conflict" : "pending", lastSync));
            Json body{{"path", key}, {"expected", existing}, {"digest", desired}, {"epoch", epoch}};
            if (!desired.is_null()) {
                const auto file = hmiRemote("/hmi-sync-file?path=" + urlEncode(key) + "&digest=" + desired.get<std::string>(), nullptr, "");
                if (file.at("revision") != role.revision || file.at("data").at("digest") != desired) throw std::runtime_error("The source HMI file changed.");
                body["data"] = file.at("data").at("data");
            }
            if (currentRole(etcd_) != role) throw std::runtime_error("Active role changed.");
            const auto applied = hmiLocal("sync-file", body);
            if (applied.value("state", "") == "conflict") conflict = true;
        };
        // Copy new versions before startup changes; delete obsolete screens last.
        for (const auto &key : paths) if (source.at("files").contains(key)) synchronizeFile(key);
        const auto startupChange = hmiSyncDecision(baseline.value("startup_known", false), baseline.value("startup", Json("")), local.at("startup"), source.at("startup"), true);
        if (startupChange == "conflict") conflict = true;
        else if (startupChange == "copy") {
            if (currentRole(etcd_) != role) throw std::runtime_error("Active role changed.");
            const auto current = hmiSyncCatalog();
            if (!hmiStartupAvailable(current.at("files"), source.at("files"), source.at("startup"))) conflict = true;
            else {
                const auto result = hmiLocal("sync-startup", {{"expected", local.at("startup")}, {"startup", source.at("startup")}, {"epoch", epoch}});
                if (result.value("state", "") == "conflict") conflict = true;
            }
        }
        for (const auto &key : paths) if (!source.at("files").contains(key)) synchronizeFile(key);
        const auto after = hmiSyncCatalog();
        if (!conflict && after.at("revision") == source.at("revision")) {
            if (source.at("revision") != lastMatching) {
                const auto confirmed = hmiRemote("/hmi-sync-catalog", nullptr, "");
                if (confirmed.at("revision") != role.revision || confirmed.at("data").at("revision") != source.at("revision"))
                    throw HmiSyncRetry("The active HMI collection changed before confirmation.");
            }
            if (currentRole(etcd_) != role) throw std::runtime_error("The active role changed before confirmation.");
            if (!hmiHistoryMatches(after)) hmiLocal("sync-ack", {{"revision", source.at("revision")}, {"epoch", epoch}});
            if (source.at("revision") != lastMatching) { lastMatching = source.at("revision"); lastSync = wallTimeMillis(); }
            return makeSummary(true, role, true, "synced", lastSync, workspaceState(localWorkspaceDigest(), payload.value("workspace_digest", Json(nullptr))));
        }
        return makeSummary(true, role, true, conflict ? "conflict" : "pending", lastSync,
            workspaceState(localWorkspaceDigest(), payload.value("workspace_digest", Json(nullptr))));
    }
    Json switchRecord() const
    { return readWorkspacePlan(etcd_.records().value(switchResultKey, Json::object())); }
    Json switchoverSnapshot() const
    {
        const auto role = readJson(roleStatusPath_);
        return {{"role", role}, {"role_age_ms", wallTimeMillis() - role.value("updated_ms", std::int64_t{0})},
            {"workspace", localWorkspaceStatus()}, {"hmi_revision", hmiSyncCatalog().at("revision")}};
    }
    Json switchoverReadiness(bool allowVacant = false) const
    {
        const auto role = currentRole(etcd_);
        auto active = role.owner;
        const auto records = etcd_.records();
        if (replacementPending(records)) return {{"ready", false}, {"reason", "A server replacement is in progress."}, {"active_node", role.owner}, {"revision", role.revision}};
        if (controlPlanPending(records)) return {{"ready", false}, {"reason", "Flow and Automation installation is in progress."}, {"active_node", role.owner}, {"revision", role.revision}};
        if (active.empty() && allowVacant) {
            const auto handoff = parseHandoff(records.contains(handoffKey) ? base64Decode(records.at(handoffKey).at("value")) : "");
            if (handoff) active = handoff.target == "peer1" ? "peer2" : "peer1";
        }
        const auto plan = readWorkspacePlan(records.value(planKey, Json::object()));
        const bool workspacePending = !plan.is_null() && plan.value("phase", "") == "committed";
        const auto hmi = readWorkspacePlan(records.value(hmiPlanKey, Json::object()));
        const bool hmiPending = !hmi.is_null() && (hmi.value("phase", "") == "preparing" || hmi.value("phase", "") == "committed");
        std::string reason;
        try {
            const auto own = switchoverSnapshot();
            const auto other = requireSuccess(peer("GET", "/switchover-snapshot", nullptr, {}, 5));
            reason = standbyReadinessReason(own, other, active, wallTimeMillis(), workspacePending, hmiPending, allowVacant && role.owner.empty());
        } catch (const std::exception &error) { reason = std::string("Standby readiness could not be verified: ") + error.what(); }
        if (currentRole(etcd_) != role) reason = "The active role changed during the readiness check.";
        return {{"ready", reason.empty()}, {"reason", reason}, {"active_node", role.owner}, {"revision", role.revision}};
    }
    void cacheSwitchResult(const Json &value)
    { std::lock_guard<std::mutex> lock(summaryMutex_); switchResult_ = value; }
    void refreshSwitchResult(const ActiveRole &role)
    {
        const auto records = etcd_.records();
        auto result = readWorkspacePlan(records.value(switchResultKey, Json::object()));
        if (!result.is_null() && result.value("phase", "") == "requested" && role.owner == member_) {
            const auto local = readJson(roleStatusPath_);
            const auto age = wallTimeMillis() - local.value("updated_ms", std::int64_t{0});
            const bool confirmed = local.value("detail", "") == "Active" && local.value("active_node", "") == member_ &&
                local.value("quorum_ok", false) && age >= 0 && age < 12000;
            const bool completed = confirmed && result.at("to") == member_;
            const bool failed = confirmed && result.at("from") == member_ && !records.contains(handoffKey);
            if (completed || failed) {
                result["phase"] = completed ? "completed" : "failed";
                result["message"] = completed ? "Switchover completed. The requested server is active." : "Switchover did not complete. The original server is active.";
                result["updated_ms"] = wallTimeMillis();
                const auto previous = records.at(switchResultKey);
                if (!etcd_.transaction({"mod(\"" + std::string(activeRoleKey) + "\") = \"" + std::to_string(role.revision) + "\"",
                        "mod(\"" + std::string(switchResultKey) + "\") = \"" + std::to_string(recordRevision(previous)) + "\""},
                        {"put " + std::string(switchResultKey) + " " + base64Encode(result.dump())})) result = switchRecord();
            }
        }
        cacheSwitchResult(result);
    }
    void switchoverRequest(const httplib::Request &request, httplib::Response &response)
    {
        std::lock_guard<std::mutex> commandLock(switchMutex_);
        const auto cookie = request.get_header_value("Cookie");
        const auto auth = requireSuccess(loopbackRequest(corePort_, "GET", "/auth/status", nullptr, {{"Cookie", cookie}}, 5));
        const auto user = auth.value("user", Json::object());
        const auto permissions = user.value("permissions", Json::array());
        const auto has = [&](const std::string &permission) { return std::find(permissions.begin(), permissions.end(), Json(permission)) != permissions.end(); };
        if (!auth.value("user_logged_in", false) || user.value("username", "") == "service" ||
            !has("opcbridge.write_tags"))
            throw ServiceError(403, "Sign in with Write tags permission.");
        const auto role = currentRole(etcd_);
        if (role.owner != member_) throw ServiceError(409, "Only the confirmed active server can request a switchover.");
        refreshSwitchResult(role);
        const auto records = etcd_.records();
        const auto existing = readWorkspacePlan(records.value(switchResultKey, Json::object()));
        if (records.contains(handoffKey) || (!existing.is_null() && existing.value("phase", "") == "requested"))
            throw ServiceError(409, "A switchover request is already in progress.");
        const auto readiness = switchoverReadiness();
        const auto bytes = randomHex(16);
        const auto id = bytes.substr(0, 8) + "-" + bytes.substr(8, 4) + "-" + bytes.substr(12, 4) + "-" + bytes.substr(16, 4) + "-" + bytes.substr(20);
        const bool ready = readiness.at("ready") == true && readiness.at("revision") == role.revision;
        Json result{{"id", id}, {"from", member_}, {"to", other_}, {"phase", ready ? "requested" : "rejected"},
            {"message", ready ? Json("Waiting for the standby to acknowledge the switchover.") : readiness.at("reason")},
            {"requested_by", user.value("username", std::string{})}, {"updated_ms", wallTimeMillis()}};
        const auto previous = records.value(switchResultKey, Json::object());
        std::vector<std::string> compares{"mod(\"" + std::string(activeRoleKey) + "\") = \"" + std::to_string(role.revision) + "\"",
            "version(\"" + std::string(handoffKey) + "\") = \"0\"",
            "mod(\"" + std::string(switchResultKey) + "\") = \"" + std::to_string(recordRevision(previous)) + "\""};
        compares.push_back("mod(\"" + std::string(replacementKey) + "\") = \"" + std::to_string(recordRevision(records.value(replacementKey, Json::object()))) + "\"");
        compares.push_back("mod(\"" + std::string(controlPlanKey) + "\") = \"" + std::to_string(recordRevision(records.value(controlPlanKey, Json::object()))) + "\"");
        std::vector<std::string> writes{"put " + std::string(switchResultKey) + " " + base64Encode(result.dump())};
        std::string lease;
        if (ready) {
            const auto grant = etcd_.request({"lease", "grant", std::to_string(handoffSeconds)});
            const auto numeric = grant.at("ID").is_string() ? std::stoll(grant.at("ID").get<std::string>()) : grant.at("ID").get<std::int64_t>();
            if (numeric == 0) throw std::runtime_error("Could not reserve the switchover request.");
            std::ostringstream stream; stream << std::hex << numeric; lease = stream.str();
            writes.push_back("put " + std::string(handoffKey) + " " + other_ + ":" + std::to_string(role.revision) + ":" + id + " --lease=" + lease);
            writes.push_back("del " + std::string(handoffAckKey));
        }
        if (!etcd_.transaction(compares, writes)) {
            if (!lease.empty()) try { etcd_.request({"lease", "revoke", lease}); } catch (const std::exception &) {}
            throw ServiceError(409, "The active role or switchover request changed. Check the result tags before trying again.");
        }
        cacheSwitchResult(result);
        jsonReply(response, {{"ok", ready}, {"request_id", id}, {"message", result.at("message")}, {"error", ready ? Json(nullptr) : result.at("message")}}, ready ? 202 : 409);
    }
    void switchoverProof(const httplib::Request &request, httplib::Response &response) const
    {
        const auto records = etcd_.records();
        const auto raw = records.contains(handoffKey) ? base64Decode(records.at(handoffKey).at("value")) : "";
        const auto parsed = parseHandoff(raw);
        if (!parsed || parsed.target != member_ || request.get_param_value("request") != raw) {
            jsonReply(response, {{"ready", false}}); return;
        }
        const auto readiness = switchoverReadiness(true);
        jsonReply(response, {{"ready", readiness.at("ready")}, {"request", raw}});
    }
    static constexpr auto hmiPlanKey = "/opcbridge/lab/role/hmi-plan";
    Json hmiPlan() const
    {
        const auto rows = etcd_.records();
        return readWorkspacePlan(rows.value(hmiPlanKey, Json::object()));
    }
    void storeHmiPlan(const Json &next, const ActiveRole &role)
    {
        const auto rows = etcd_.records();
        if (currentRole(etcd_) != role || role.owner != member_) throw std::runtime_error("The active server changed. Reopen HMI setup.");
        if (replacementPending(rows)) throw std::runtime_error("Finish or cancel the server replacement before changing the HMI collection.");
        if (controlPlanPending(rows)) throw std::runtime_error("Finish or cancel Flow and Automation installation before changing the HMI collection.");
        const auto previous = rows.value(hmiPlanKey, Json::object());
        if (!etcd_.transaction({"mod(\"" + std::string(activeRoleKey) + "\") = \"" + std::to_string(role.revision) + "\"",
                "mod(\"" + std::string(hmiPlanKey) + "\") = \"" + std::to_string(recordRevision(previous)) + "\"",
                "mod(\"" + std::string(controlPlanKey) + "\") = \"" + std::to_string(recordRevision(rows.value(controlPlanKey, Json::object()))) + "\"",
                "mod(\"" + std::string(replacementKey) + "\") = \"" + std::to_string(recordRevision(rows.value(replacementKey, Json::object()))) + "\""},
                {"put " + std::string(hmiPlanKey) + " " + base64Encode(next.dump())}))
            throw std::runtime_error("The HMI setup or active server changed. Reopen setup.");
    }
    bool hmiMergePending() const
    {
        const auto current = hmiPlan();
        if (!current.is_null() && current.value("phase", "") == "applied") hmiLocal("release", {{"id", current.at("id")}});
        return !current.is_null() && (current.value("phase", "") == "preparing" || current.value("phase", "") == "committed");
    }
    Json hmiLocal(const std::string &action, const Json &body = nullptr) const
    {
        if (action == "catalog" || action == "sync-catalog" || action == "snapshot-lock") std::call_once(hmiInitialized_, [&] { requireSuccess(loopbackRequest(hmiPort_, "GET", "/api/screens")); });
        const auto token = readText(controlSocket_.parent_path() / "accounts-token");
        httplib::Client client("127.0.0.1", hmiPort_);
        const auto result = httpRequest(client, body.is_null() ? "GET" : "POST", "/api/redundancy-merge/" + action,
            body, {{"X-OPCBridge-Redundancy-Token", token}}, 40, 56 * 1024 * 1024);
        if (result.status == 409) checkHmiRetry(result.body);
        return requireSuccess(result);
    }
    Json hmiRemote(const std::string &path, const Json &body, const std::string &cookie) const
    {
        httplib::SSLClient client(hosts_.at(other_), peerPort_, (directory_ / "member.crt").string(), (directory_ / "member.key").string());
        client.set_ca_cert_path((directory_ / "ca.crt").string());
        const auto expected = other_;
        client.set_server_certificate_verifier([this, expected](SSL *connection) {
            std::unique_ptr<X509, decltype(&X509_free)> certificate(SSL_get1_peer_certificate(connection), X509_free);
            return enrolledCertificateAllowed(directory_, certificate.get(), expected) ? httplib::NoDecisionMade : httplib::CertificateRejected;
        });
        const auto result = httpRequest(client, body.is_null() ? "GET" : "POST", path, body,
            {{"Cookie", cookie}}, 50, 56 * 1024 * 1024);
        if (result.status == 409) checkHmiRetry(result.body);
        return requireSuccess(result);
    }
    Json localControlCatalog(const std::string &cookie, const Json &components = Json::array({"automation", "flow"})) const
    {
        const Json scope{{"components", controlComponents(components)}};
        auto configuration = emptyControlConfiguration();
        Json configured{{"flow", false}, {"automation", false}};
        if (controlIncludes(scope, "automation")) {
            const auto automation = requireSuccess(loopbackRequest(corePort_, "GET", "/redundancy/automation-config", nullptr, {{"Cookie", cookie}}, 10));
            configuration["automation"] = automation.at("automation"); configured["automation"] = automation.value("redundant", false);
        }
        if (controlIncludes(scope, "flow")) {
            const auto flows = requireSuccess(loopbackRequest(flowPort_, "GET", "/configuration", nullptr, {}, 10));
            configuration["drafts"] = flows.at("drafts"); configuration["deployed"] = flows.at("deployed"); configured["flow"] = flows.value("redundant", false);
        }
        auto result = controlCatalog(configuration); result["configured"] = configured; return result;
    }
    static Json requestControlComponents(const httplib::Request &request) {
        const auto component = request.get_param_value("component");
        return component.empty() ? controlComponents() : controlComponents(Json::array({component}));
    }
    Json controlSourceCatalogs(const std::string &cookie, const Json &components) const {
        const auto suffix = components.size() == 1 ? "?component=" + components.at(0).get<std::string>() : std::string{};
        return {{member_, localControlCatalog(cookie, components)}, {other_, requireSuccess(peer("GET", "/control-merge-catalog" + suffix, nullptr, {{"Cookie", cookie}}, 25))}};
    }
    void controlRuntimeAuthorization(const httplib::Request &request, httplib::Response &response) const
    {
        authorizeWorkspace(request); authorizeWorkspace(request, "suite.manage_server");
        const auto role = currentRole(etcd_);
        const auto body = Json::parse(request.body);
        const auto plan = readControlPlan(etcd_.records());
        const auto proof = controlRuntimeProof(plan, member_, {{"member", role.owner}, {"revision", role.revision}}, body);
        const auto action = proof.at("action").get<std::string>();
        if (plan.contains("workspace_revision") && action != "status" && action != "cancel") {
            const auto workspace = localWorkspaceStatus();
            const bool preparing = plan.at("phase") == "preparing" || plan.at("phase") == "prepared";
            if (workspace.at("digest") != plan.at("workspace_revision"))
                throw std::runtime_error(preparing ? "The applied Workspace changed. Cancel this preparation and review control setup again." :
                    "The applied Workspace changed during installation. Restore the reviewed Workspace before resuming this operation.");
            if (preparing && !workspace.value("ready_for_takeover", false))
                throw std::runtime_error("A Workspace reload is pending. Wait for it to finish, then retry control setup.");
        }
        if (currentRole(etcd_) != role) throw std::runtime_error("The active control authority changed.");
        jsonReply(response, proof);
    }
    Json controlParticipant(const std::string &action, const Json &body, const std::string &cookie, const ActiveRole &role)
    {
        std::unique_lock<std::mutex> participantLock(controlParticipantMutex_, std::try_to_lock);
        if (!participantLock.owns_lock()) throw ServiceError(409, "A local control installation step is already running. Retry after it finishes.");
        const auto plan = readControlPlan(etcd_.records());
        if (plan.is_null() || body.at("operation_id") != plan.at("operation_id") || body.at("revision") != plan.at("candidate_revision") ||
            body.at("configuration") != plan.at("candidate") || body.at("expected_revision") != plan.at("expected_revisions").at(member_))
            throw std::runtime_error("The control installation collection changed.");
        const auto runtime = [&, plan, role](const std::string &component, const std::string &step) {
            Json payload{{"operation_id", plan.at("operation_id")}, {"candidate_revision", plan.at("candidate_revision")}, {"member", member_},
                {"component", component}, {"action", step}, {"authority", {{"member", role.owner}, {"revision", role.revision}}}};
            const auto result = requireSuccess(loopbackRequest(corePort_, "POST", "/redundancy/control-runtime", payload, {{"Cookie", cookie}}, 180));
            if (result.value("protocol", 0) != 1 || result.at("operation_id") != plan.at("operation_id"))
                throw std::runtime_error("Update the local control runtimes before installing redundant definitions.");
            if (step == "resume" && !result.value("redundant", false)) throw std::runtime_error("Update the local runtime: component redundancy setup was not confirmed.");
            return result;
        };
        const auto authorize = [&, plan, role](const std::string &operation, const std::string &revision, const std::string &step) {
            const auto records = etcd_.records(); const auto current = readControlPlan(records);
            if (current.is_null() || operation != plan.at("operation_id") || revision != plan.at("candidate_revision") ||
                current.at("operation_id") != operation || current.at("candidate_revision") != revision ||
                !ownsRevision(records.value(activeRoleKey, Json::object()), role.owner, role.revision)) return false;
            const auto phase = current.at("phase").get<std::string>();
            if ((phase == "preparing" || phase == "prepared") && current.at("authority") != Json{{"member", role.owner}, {"revision", role.revision}}) return false;
            if (step == "prepare") return phase == "preparing";
            if (step == "pause") return phase == "prepared";
            if (step == "install") return phase == "committed" || phase == "applied";
            if (step == "release") return phase == "applied" || phase == "completed";
            return step == "cancel" && (phase == "cancelling" || phase == "cancelled");
        };
        auto hooks = controlParticipantHooks(plan, [&] { return localControlCatalog(cookie, plan.value("components", Json::array({"automation", "flow"}))); }, runtime, authorize);
        ControlInstallStore store(directory_ / "control-install", std::move(hooks));
        const auto operation = plan.at("operation_id").get<std::string>();
        if (action == "prepare") return store.prepare(operation, body.at("expected_revision"), plan.at("candidate"));
        if (action == "pause") return store.pause(operation);
        if (action == "install") return store.install(operation);
        if (action == "release") return store.release(operation);
        if (action == "cancel") return store.cancel(operation, body);
        throw std::invalid_argument("Unknown control installation step.");
    }
    void controlMergeApply(bool remote, const httplib::Request &request, httplib::Response &response)
    {
        authorizeWorkspace(request); authorizeWorkspace(request, "suite.manage_server");
        const auto role = currentRole(etcd_); const auto cookie = request.get_header_value("Cookie");
        if ((remote && role.owner != other_) || (!remote && role.owner != member_)) throw std::runtime_error("Use the confirmed active server at the shared IP for control installation.");
        if (remote) {
            if (request.method != "POST" || request.path != "/control-merge-step") throw std::runtime_error("Unsupported remote control installation request.");
            const auto body = Json::parse(request.body);
            jsonReply(response, controlParticipant(body.at("action"), body, cookie, role)); return;
        }
        if (request.path != "/control-merge-apply") throw std::runtime_error("Unsupported control installation request.");
        if (request.method == "GET") { jsonReply(response, {{"ok", true}, {"plan", readControlPlan(etcd_.records())}, {"running", controlRunActive_.load()}}); return; }
        std::unique_lock<std::mutex> lock(controlApplyMutex_, std::try_to_lock);
        if (!lock.owns_lock()) throw ServiceError(409, "A control installation step is already running. Retry after it finishes.");
        const auto participant = [&](const std::string &member, const std::string &action, const Json &payload) {
            if (member == member_) return controlParticipant(action, payload, cookie, role);
            auto body = payload; body["action"] = action;
            return requireSuccess(peer("POST", "/control-merge-step", body, {{"Cookie", cookie}}, 240));
        };
        ControlApplyCoordinator coordinator(nativeControlApplyHooks(etcd_, member_, participant));
        const auto body = Json::parse(request.body);
        const bool serverRun = body.at("action") == "run";
        const auto action = serverRun ? body.at("command").get<std::string>() : body.at("action").get<std::string>();
        struct Running { std::atomic<bool> &flag; bool active; Running(std::atomic<bool> &value, bool run) : flag(value), active(run) { if (active) flag = true; } ~Running() { if (active) flag = false; } } running(controlRunActive_, serverRun);
        Json plan;
        if (action == "begin" || action == "edit") {
            const auto selection = body.at(action == "edit" ? "change" : "selection");
            const auto components = action == "edit" ? controlComponents(Json::array({selection.at("component")})) : controlComponents(selection.value("components", Json::array({"automation", "flow"})));
            const auto catalogs = controlSourceCatalogs(cookie, components);
            if (action == "edit") for (const auto *peer : {"peer1", "peer2"})
                if (!catalogs.at(peer).at("configured").value(selection.at("component").get<std::string>(), false)) throw std::runtime_error("Complete this feature’s redundancy setup before editing through the shared IP.");
            auto prepared = action == "edit" ? prepareControlEdit(catalogs, selection, wallTimeMillis()) : prepareMappedControlCollection(catalogs, selection);
            const auto ownWorkspace = localWorkspaceStatus(), remoteWorkspace = requireSuccess(peer("GET", "/control-workspace-status", nullptr, {{"Cookie", cookie}}, 10));
            if (!ownWorkspace.value("ready_for_takeover", false) || !remoteWorkspace.value("ready_for_takeover", false) || ownWorkspace.at("digest") != remoteWorkspace.at("digest"))
                throw std::runtime_error("Merge and apply the same Workspace on both servers before installing Flows and Automation.");
            const auto workspaceCatalog = catalog();
            auto reviews = selection.value("code_reference_reviews", Json::array());
            if (serverRun && action == "edit" && selection.at("component") == "automation" && selection.at("action") == "save") {
                // The normal editor's Save is the operator's explicit approval
                // of this code version, as on a standalone server. Runtime
                // validation still proves syntax and known bindings.
                reviews = Json::array(); std::set<std::string> seen;
                const auto report = controlReferenceReport(prepared.at("configuration"), workspaceCatalog);
                for (const auto &issue : report.at("issues")) {
                    if (issue.at("problem") != "manual_code_review" && issue.at("problem") != "runtime_reference_review") continue;
                    Json review{{"section", issue.at("section")}, {"item_id", issue.at("item_id")}, {"location", issue.at("location")}, {"source_revision", issue.at("source_revision")}, {"workspace_revision", issue.at("workspace_revision")}};
                    if (seen.insert(review.dump()).second) reviews.push_back(review);
                }
            }
            const auto references = reviewedControlReferenceReport(prepared.at("configuration"), workspaceCatalog, reviews, !(action == "edit" && selection.at("component") == "flow"), !prepared.value("draft_only", false));
            if (!references.at("complete").get<bool>()) {
                std::string message = "Cannot save: "; std::size_t shown = 0;
                for (const auto &issue : references.at("issues")) {
                    if (shown++ == 3) { message += "; additional references need correction"; break; }
                    if (shown > 1) message += "; ";
                    auto problem = issue.at("problem").get<std::string>(); std::replace(problem.begin(), problem.end(), '_', ' ');
                    message += issue.value("name", "Flow") + ": " + problem;
                    if (issue.contains("tag")) message += " (" + issue.at("tag").get<std::string>() + ")";
                }
                throw std::runtime_error(message);
            }
            prepared["workspace_revision"] = ownWorkspace.at("digest");
            plan = coordinator.begin(body.at("operation_id"), prepared);
        } else if (action == "resume") {
            plan = readControlPlan(etcd_.records());
            if (plan.is_null() || plan.at("operation_id") != body.at("operation_id")) throw std::runtime_error("The pending save changed. Refresh its status.");
        } else if (action == "step") plan = coordinator.step(body.at("operation_id"));
        else if (action == "cancel") plan = coordinator.cancel(body.at("operation_id"));
        else throw std::invalid_argument("Unknown control installation action.");
        if (serverRun) {
            while (plan.at("phase") != "completed" && plan.at("phase") != "cancelled") {
                if (stopping_) throw std::runtime_error("Save paused while the service restarts. It can be resumed.");
                plan = coordinator.step(body.at("operation_id"));
            }
        }
        jsonReply(response, {{"ok", true}, {"plan", plan}, {"phase", plan.at("phase")}});
    }
    void controlMergePreview(bool remote, const httplib::Request &request, httplib::Response &response)
    {
        authorizeWorkspace(request);
        authorizeWorkspace(request, "suite.manage_server"); // Same permission as the Flow editor.
        const auto role = currentRole(etcd_);
        if ((!remote && role.owner != member_) || (remote && role.owner != other_))
            throw std::runtime_error("Open Flow and Automation setup through SCADA at the shared IP.");
        const auto cookie = request.get_header_value("Cookie");
        if (remote) {
            if (request.method != "GET" || request.path != "/control-merge-catalog") throw std::invalid_argument("Unsupported control catalog request.");
            const auto catalog = localControlCatalog(cookie, requestControlComponents(request));
            if (currentRole(etcd_) != role) throw std::runtime_error("The active server changed. Reopen setup.");
            jsonReply(response, catalog); return;
        }
        if (request.path != "/control-merge-preview" || (request.method != "GET" && request.method != "POST"))
            throw std::invalid_argument("Unsupported control collection request.");
        const auto records = etcd_.records();
        if (controlPlanPending(records)) {
            jsonReply(response, {{"ok", true}, {"catalogs", Json::object()}, {"plan", readControlPlan(records)}, {"running", controlRunActive_.load()}, {"apply_available", true}, {"node_names", fs::exists(directory_.parent_path() / "member-names.json") ? readJson(directory_.parent_path() / "member-names.json") : Json::object()}}); return;
        }
        const auto proposed = request.method == "POST" ? Json::parse(request.body) : Json::object();
        const auto selection = proposed.contains("change") ? proposed.at("change") : proposed;
        const auto components = proposed.contains("change") ? controlComponents(Json::array({selection.at("component")})) : request.method == "POST" ? controlComponents(selection.value("components", Json::array({"automation", "flow"}))) : requestControlComponents(request);
        const auto catalogs = controlSourceCatalogs(cookie, components);
        Json result{{"ok", true}, {"catalogs", catalogs}, {"plan", readControlPlan(records)}, {"apply_available", true}, {"authority_revision", role.revision}};
        result["components"] = components;
        const auto namesPath = directory_.parent_path() / "member-names.json";
        result["node_names"] = fs::exists(namesPath) ? readJson(namesPath) : Json::object();
        if (request.method == "POST") {

            result["candidate"] = proposed.contains("change") ? prepareControlEdit(catalogs, selection, wallTimeMillis()) : prepareMappedControlCollection(catalogs, selection);
            const auto workspace = catalog();
            result["reference_report"] = reviewedControlReferenceReport(result.at("candidate").at("configuration"), workspace, selection.value("code_reference_reviews", Json::array()), !(proposed.contains("change") && selection.at("component") == "flow"), !result.at("candidate").value("draft_only", false));
            result["connection_choices"] = Json::array();
            for (const auto &connection : workspace.at("connections"))
                result["connection_choices"].push_back({{"id", connection.at("id")}, {"name", connection.value("name", "Unnamed connection")}, {"driver", connection.value("driver", "")}});
        }
        if (currentRole(etcd_) != role) throw std::runtime_error("The active server changed. Reopen setup.");
        jsonReply(response, result);
    }
    void authorizeHmi(const httplib::Request &request) const
    {
        authorizeWorkspace(request);
        authorizeWorkspace(request, "hmi.edit_screens");
    }
    void hmiMergeRequest(bool remote, const httplib::Request &request, httplib::Response &response)
    {
        authorizeHmi(request);
        const auto cookie = request.get_header_value("Cookie");
        const auto role = currentRole(etcd_);
        if (!remote && role.owner != member_) throw std::runtime_error("Open HMI setup through SCADA at the shared IP.");
        if (remote && role.owner != other_) throw std::runtime_error("HMI setup must be coordinated by the active server.");
        std::lock_guard<std::mutex> lock(screenMutex_);
        if (currentRole(etcd_) != role) throw std::runtime_error("The active server changed. Reopen HMI setup.");
        if (request.path == "/hmi-merge-catalog") { jsonReply(response, hmiLocal("catalog")); return; }
        if (request.path == "/hmi-merge-preview" && !remote) {
            Json names = Json::object();
            if (fs::exists(directory_.parent_path() / "member-names.json")) names = readJson(directory_.parent_path() / "member-names.json");
            const auto pending = hmiPlan();
            const bool interrupted = !pending.is_null() && (pending.value("phase", "") == "preparing" || pending.value("phase", "") == "committed");
            if (!pending.is_null() && pending.value("phase", "") == "applied") {
                hmiLocal("release", {{"id", pending.at("id")}});
                hmiRemote("/hmi-merge-step", {{"id", pending.at("id")}, {"action", "release"}}, cookie);
            }
            const Json catalogs = interrupted ? Json::object() : Json{{member_, hmiLocal("catalog")}, {other_, hmiRemote("/hmi-merge-catalog", nullptr, cookie)}};
            jsonReply(response, {{"ok", true}, {"local_peer", member_}, {"other_peer", other_}, {"node_names", names},
                {"catalogs", catalogs}, {"plan", pending}}); return;
        }
        const auto body = Json::parse(request.body);
        if (request.path == "/hmi-merge-step" && remote) {
            const auto current = hmiPlan();
            if (current.is_null() || body.at("id") != current.at("id")) throw std::runtime_error("The HMI setup operation changed.");
            const auto action = body.at("action").get<std::string>();
            const auto phase = current.value("phase", "");
            if (action == "file") {
                if (phase != "preparing") throw std::runtime_error("HMI preparation is no longer active.");
                jsonReply(response, hmiLocal("file?path=" + urlEncode(body.at("path")) + "&digest=" + urlEncode(body.at("digest")))); return;
            }
            const std::set<std::string> preparing{"prepare", "stage", "seal", "cancel"}, committed{"install", "finish"};
            if (!((phase == "preparing" && preparing.count(action)) || (phase == "committed" && committed.count(action)) || (phase == "applied" && action == "release")))
                throw std::runtime_error("That HMI setup step is not permitted now.");
            if (action == "prepare" && (body.at("manifest") != current.at("manifest") || body.at("expected") != current.at("expected").at(member_)))
                throw std::invalid_argument("The HMI collection changed.");
            jsonReply(response, hmiLocal(action, body)); return;
        }
        if (request.path != "/hmi-merge-apply" || remote) throw std::invalid_argument("Unsupported HMI setup request.");
        const auto step = [&](const std::string &target, const std::string &action, Json payload) {
            payload["action"] = action;
            return target == member_ ? hmiLocal(action, payload) : hmiRemote("/hmi-merge-step", payload, cookie);
        };
        auto current = hmiPlan();
        if (body.value("cancel", false)) {
            if (current.is_null() || current.value("phase", "") != "preparing") throw std::runtime_error("Only an uncommitted HMI preparation can be cancelled.");
            for (const auto &target : {member_, other_}) {
                step(target, "cancel", {{"id", current.at("id")}});
            }
            current["phase"] = "cancelled"; storeHmiPlan(current, role);
            jsonReply(response, {{"ok", true}, {"phase", "cancelled"}}); return;
        }
        if (current.is_null() || current.value("phase", "") != "committed") {
            if (!current.is_null() && current.value("phase", "") == "preparing") throw std::runtime_error("Cancel the interrupted HMI preparation before starting again.");
            if (body.value("resume", false)) throw std::runtime_error("There is no committed HMI setup to resume.");
            const auto id = body.at("id").get<std::string>();
            if (!std::regex_match(id, std::regex("[a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12}"))) throw std::invalid_argument("Invalid HMI setup operation.");
            const auto choices = body.at("choices"), expected = body.at("expected");
            if (!choices.is_object() || choices.size() > 20000) throw std::invalid_argument("Invalid HMI file selection.");
            Json catalogs{{member_, hmiLocal("catalog")}, {other_, hmiRemote("/hmi-merge-catalog", nullptr, cookie)}};
            Json manifest{{"files", Json::object()}, {"startup", body.at("startup")}};
            for (const auto &target : {member_, other_}) if (catalogs.at(target).at("revision") != expected.at(target)) throw std::runtime_error("HMI files changed after preview. Reopen setup.");
            bool hasScreen = false;
            for (const auto &choice : choices.items()) {
                if (!choice.value().is_string()) throw std::invalid_argument("Choose a source for every HMI conflict.");
                const auto source = choice.value().get<std::string>();
                if (source != member_ && source != other_) throw std::invalid_argument("Invalid HMI source.");
                if (!catalogs.at(source).at("files").contains(choice.key())) throw std::invalid_argument("The source HMI file is missing.");
                manifest["files"][choice.key()] = catalogs.at(source).at("files").at(choice.key());
                if (choice.key().rfind("screens/", 0) == 0) hasScreen = true;
            }
            if (!hasScreen && manifest.at("startup") != "") throw std::invalid_argument("An empty HMI result must have no startup screen.");
            current = {{"id", id}, {"phase", "preparing"}, {"manifest", manifest}, {"expected", expected}};
            if (current.dump().size() > 512 * 1024) throw std::invalid_argument("HMI setup collection is too large.");
            storeHmiPlan(current, role); // Both screen-sync loops now stop at their next quorum read.
            for (const auto &target : {member_, other_}) step(target, "prepare", {{"id", id}, {"expected", expected.at(target)}, {"manifest", manifest}});
            for (const auto &choice : choices.items()) {
                const auto digest = manifest.at("files").at(choice.key()).get<std::string>();
                const auto source = choice.value().get<std::string>();
                const auto file = source == member_ ? hmiLocal("file?path=" + urlEncode(choice.key()) + "&digest=" + digest)
                    : hmiRemote("/hmi-merge-step", {{"id", id}, {"action", "file"}, {"path", choice.key()}, {"digest", digest}}, cookie);
                for (const auto &target : {member_, other_}) step(target, "stage", {{"id", id}, {"path", choice.key()}, {"digest", digest}, {"data", file.at("data")}});
            }
            for (const auto &target : {member_, other_}) step(target, "seal", {{"id", id}});
            current["phase"] = "committed"; storeHmiPlan(current, role);
        }
        const auto id = current.at("id");
        Json revisions = Json::array();
        for (const auto &target : {other_, member_}) revisions.push_back(step(target, "install", {{"id", id}}).at("revision"));
        if (revisions.at(0) != revisions.at(1)) throw std::runtime_error("The HMI collections did not verify on both servers.");
        // Clear per-screen conflict baselines only after both collections have verified.
        for (const auto &target : {member_, other_}) step(target, "finish", {{"id", id}});
        current["phase"] = "applied"; storeHmiPlan(current, role);
        for (const auto &target : {member_, other_}) step(target, "release", {{"id", id}});
        jsonReply(response, {{"ok", true}, {"phase", "applied"}});
    }
    std::pair<std::string, std::string> screenRevision(const httplib::Request &request) const
    {
        const auto path = request.get_param_value("path"), digest = request.get_param_value("revision");
        if (path.empty() || !std::regex_match(digest, std::regex("[0-9a-f]{64}"))) throw std::invalid_argument("Invalid screen revision.");
        return {path, digest};
    }
    void replacementHmi(bool remote, const httplib::Request &request, httplib::Response &response)
    {
        if (!remote) {
            const auto token = readText(controlSocket_.parent_path() / "accounts-token");
            if (token.empty() || !constantEqual(request.get_header_value("X-OPCBridge-Enrollment"), token)) throw ServiceError(403, "Local replacement authorization is required.");
        }
        std::lock_guard<std::mutex> lock(replacementMutex_);
        const auto body = Json::parse(request.body);
        const auto id = body.at("operation_id").get<std::string>(), hmiId = replacementHmiId(id);
        const auto records = etcd_.records();
        const auto plan = readWorkspacePlan(records.value(replacementKey, Json::object()));
        if (plan.is_null() || plan.value("operation_id", "") != id || plan.value("phase", "") != "restoring_hmi" ||
            plan.value("cluster_identity", "") != cluster_ ||
            plan.value("source_member", "") != (remote ? other_ : member_) ||
            plan.value("failed_member", "") != (remote ? member_ : other_) ||
            !ownsRevision(records.value(activeRoleKey, Json::object()), plan.at("source_member"), plan.at("authority_revision")))
            throw ServiceError(409, "The confirmed replacement restoration authority changed.");
        Json result;
        if (remote) {
            const auto hold = readJson(directory_.parent_path() / "enrollment/replacement-hold.json");
            if (hold.value("operation_id", "") != id) throw ServiceError(409, "The replacement role hold could not be confirmed.");
            const auto action = body.at("action").get<std::string>();
            const std::set<std::string> allowed{"catalog", "prepare", "stage", "seal", "install", "finish", "release"};
            if (!allowed.count(action) || (action != "catalog" && body.at("payload").value("id", "") != hmiId))
                throw ServiceError(400, "Invalid replacement HMI action.");
            result = hmiLocal(action, action == "catalog" ? Json(nullptr) : body.at("payload"));
        } else {
            const auto local = readJson(roleStatusPath_);
            const auto age = wallTimeMillis() - local.value("updated_ms", std::int64_t{0});
            if (local.value("member", "") != member_ || local.value("active_node", "") != member_ ||
                local.value("detail", "") != "Active" || !local.value("quorum_ok", false) || age < 0 || age >= 12000)
                throw ServiceError(409, "The replacement source is not locally confirmed active.");
            ReplacementHmiRestore restore(directory_.parent_path() / "enrollment/replacement" / (id + ".hmi.json"),
                [&](const auto &action, const auto &payload) { return hmiLocal(action, payload); },
                [&](const auto &action, const auto &payload) { return hmiRemote("/replacement-hmi-step", {{"operation_id", id}, {"action", action}, {"payload", payload}}, ""); });
            result = restore.step(id);
        }
        const auto fresh = etcd_.records();
        if (recordRevision(fresh.value(replacementKey, Json::object())) != recordRevision(records.value(replacementKey, Json::object())) ||
            !ownsRevision(fresh.value(activeRoleKey, Json::object()), plan.at("source_member"), plan.at("authority_revision")))
            throw ServiceError(409, "Replacement authority changed during restoration. Retry after it is confirmed.");
        jsonReply(response, result);
    }
    Json replacementWorkspaceAuthority(bool remote, const httplib::Request &request, const Json &body) const
    {
        if (!remote) {
            const auto token = readText(controlSocket_.parent_path() / "accounts-token");
            if (token.empty() || !constantEqual(request.get_header_value("X-OPCBridge-Enrollment"), token)) throw ServiceError(403, "Local replacement authorization is required.");
        }
        const auto id = body.at("operation_id").get<std::string>(); replacementHmiId(id);
        const auto records = etcd_.records();
        const auto plan = readWorkspacePlan(records.value(replacementKey, Json::object()));
        if (plan.is_null() || plan.value("operation_id", "") != id || plan.value("phase", "") != "restoring_workspace" ||
            plan.value("cluster_identity", "") != cluster_ ||
            !ownsRevision(records.value(activeRoleKey, Json::object()), plan.at("source_member"), plan.at("authority_revision")))
            throw ServiceError(409, "The confirmed replacement Workspace authority changed.");
        const bool source = plan.value("source_member", "") == member_ && plan.value("failed_member", "") == other_;
        const bool target = plan.value("source_member", "") == other_ && plan.value("failed_member", "") == member_;
        if ((!source && !target) || (remote && !target)) throw ServiceError(409, "This server is not the intended replacement Workspace target.");
        if (target) {
            const auto hold = readJson(directory_.parent_path() / "enrollment/replacement-hold.json");
            if (hold.value("operation_id", "") != id) throw ServiceError(409, "The replacement role hold could not be confirmed.");
        } else {
            const auto role = readJson(roleStatusPath_);
            const auto age = wallTimeMillis() - role.value("updated_ms", std::int64_t{0});
            if (role.value("member", "") != member_ || role.value("active_node", "") != member_ || role.value("detail", "") != "Active" ||
                !role.value("quorum_ok", false) || age < 0 || age >= 12000) throw ServiceError(409, "The replacement source is not locally confirmed active.");
        }
        return {{"ok", true}, {"source", source}, {"expected_revision", plan.at("source_revisions").at("workspace")}, {"authority_revision", plan.at("authority_revision")}};
    }
    Json replacementCore(const Json &body) const
    {
        httplib::Client client("127.0.0.1", corePort_);
        return requireSuccess(httpRequest(client, "POST", "/redundancy/replacement-workspace", body,
            {{"X-OPCBridge-Enrollment", readText(controlSocket_.parent_path() / "accounts-token")}}, 45, 56 * 1024 * 1024));
    }
    void replacementWorkspace(bool remote, const httplib::Request &request, httplib::Response &response)
    {
        const auto body = Json::parse(request.body);
        const auto authority = replacementWorkspaceAuthority(remote, request, body);
        const auto id = body.at("operation_id").get<std::string>();
        if (request.path == "/replacement-workspace-authority") {
            const auto action = body.at("action").get<std::string>();
            if ((authority.at("source") == true && action != "export") || (authority.at("source") == false && action != "status" && action != "install"))
                throw ServiceError(403, "This replacement Workspace action is not allowed on this server.");
            jsonReply(response, authority); return;
        }
        std::lock_guard<std::mutex> lock(replacementMutex_);
        Json result;
        if (remote) {
            const auto action = body.at("action").get<std::string>();
            if (action != "status" && action != "install") throw ServiceError(400, "Invalid replacement Workspace action.");
            result = replacementCore(body);
        } else {
            if (authority.at("source") != true) throw ServiceError(409, "Restore the Workspace from the surviving active server.");
            const auto workspace = localWorkspaceStatus();
            if (!workspace.value("ready_for_takeover", false) || workspace.at("digest") != authority.at("expected_revision"))
                throw ServiceError(409, "The source Workspace changed after replacement preparation.");
            result = requireSuccess(peer("POST", "/replacement-workspace-step", {{"operation_id", id}, {"action", "status"}}, {}, 50));
            if (!result.value("ready", false) && !result.value("loading", false)) {
                const auto exported = replacementCore({{"operation_id", id}, {"action", "export"}});
                if (exported.at("revision") != authority.at("expected_revision")) throw ServiceError(409, "The exported Workspace does not match its source revision.");
                result = requireSuccess(peer("POST", "/replacement-workspace-step", {{"operation_id", id}, {"action", "install"}, {"files", exported.at("files")}}, {}, 50));
            }
        }
        const auto fresh = replacementWorkspaceAuthority(remote, request, body);
        if (fresh != authority || result.at("revision") != authority.at("expected_revision")) throw ServiceError(409, "Replacement Workspace authority changed during restoration.");
        if (!remote) {
            const auto applied = localWorkspaceStatus();
            if (!applied.value("ready_for_takeover", false) || applied.at("digest") != authority.at("expected_revision"))
                throw ServiceError(409, "The applied source Workspace changed during restoration.");
        }
        jsonReply(response, result);
    }
    Json replacementAccountProof(bool remote, const httplib::Request &request, const Json &body) const
    {
        if (!remote) {
            const auto token = readText(controlSocket_.parent_path() / "accounts-token");
            if (token.empty() || !constantEqual(request.get_header_value("X-OPCBridge-Enrollment"), token)) throw ServiceError(403, "Local account recovery authorization is required.");
        }
        const auto id = body.at("operation_id").get<std::string>(); replacementHmiId(id);
        const auto records = etcd_.records();
        const auto plan = readWorkspacePlan(records.value(replacementKey, Json::object()));
        const auto phase = plan.is_null() ? "" : plan.value("phase", "");
        const bool maintenance = phase == "completed";
        if (plan.is_null() || plan.value("operation_id", "") != id || plan.value("cluster_identity", "") != cluster_ ||
            (phase != "restoring_accounts" && phase != "verifying" && phase != "admitting" && !maintenance)) throw ServiceError(409, "Account recovery authority changed.");
        if (!maintenance && !ownsRevision(records.value(activeRoleKey, Json::object()), plan.at("source_member"), plan.at("authority_revision")))
            throw ServiceError(409, "The account recovery source lost authority.");
        const bool source = plan.value("source_member", "") == member_ && plan.value("failed_member", "") == other_;
        const bool target = plan.value("source_member", "") == other_ && plan.value("failed_member", "") == member_;
        if ((!source && !target) || (remote && !target)) throw ServiceError(409, "Unexpected account recovery member.");
        if (target && !maintenance) {
            const auto path = directory_.parent_path() / "enrollment/replacement-hold.json";
            if (fs::exists(path)) {
                if (readJson(path).value("operation_id", "") != id) throw ServiceError(409, "The replacement role hold could not be confirmed.");
            } else {
                const auto journal = readJson(directory_.parent_path() / "enrollment/replacement-target.json");
                if (replacementRoleEligible(records, member_) || journal.value("operation_id", "") != id ||
                    (journal.value("phase", "") != "role_enabled" && journal.value("phase", "") != "role_enabling")) throw ServiceError(409, "The replacement role hold could not be confirmed.");
            }
        }
        const auto action = body.at("action").get<std::string>();
        if ((action == "promote" && (!source || phase != "restoring_accounts")) ||
            (action == "snapshot" && !source) || (action == "install" && !target) ||
            (action == "pause" && phase != "restoring_accounts") ||
            (action != "promote" && action != "snapshot" && action != "install" && action != "status" && action != "pause"))
            throw ServiceError(403, "This account recovery action is not allowed on this server.");
        return {{"ok", true}, {"source", source}, {"source_member", plan.at("source_member")},
            {"source_name", plan.at("source_hostname")}, {"source_url", "http://" + hosts_.at(plan.at("source_member").get<std::string>()).get<std::string>() + ":8080"},
            {"retired_address", plan.value("failed_address", "")}, {"retired_hostname", plan.value("failed_hostname", "")},
            {"maintenance", maintenance}, {"authority_revision", maintenance ? Json(nullptr) : plan.at("authority_revision")}};
    }
    Json accountCore(const Json &body) const
    {
        return requireSuccess(loopbackRequest(corePort_, "POST", "/redundancy/replacement-accounts", body,
            {{"X-OPCBridge-Enrollment", readText(controlSocket_.parent_path() / "accounts-token")}}, 15));
    }
    void pauseAccountSync(const std::string &id) const
    {
        requireSuccess(loopbackRequest(scadaPort_, "POST", "/api/redundancy/accounts-local", {{"action", "replacement-pause"}, {"operation_id", id}},
            {{"X-OPCBridge-Enrollment", readText(controlSocket_.parent_path() / "accounts-token")}}, 15));
    }
    Json transferAccounts(const std::string &id, bool maintenance)
    {
        if (!maintenance) { pauseAccountSync(id); accountCore({{"operation_id", id}, {"action", "promote"}}); }
        const auto directory = accountCore({{"operation_id", id}, {"action", "snapshot"}});
        const auto copied = requireSuccess(peer("POST", "/replacement-account-step", {{"operation_id", id}, {"action", "install"},
            {"directory", directory.at("directory")}}, {}, 30));
        const auto after = accountCore({{"operation_id", id}, {"action", "status"}});
        return {{"ok", true}, {"ready", directory.at("digest") == copied.at("digest") && after.at("digest") == directory.at("digest") && after.at("mode") == "local" && copied.at("mode") == "central"}, {"digest", after.at("digest")}};
    }
    void synchronizeAccounts()
    {
        while (!stopping_) {
            try {
                const auto plan = readWorkspacePlan(etcd_.records().value(replacementKey, Json::object()));
                if (!plan.is_null() && plan.value("phase", "") == "completed") {
                    const auto id = plan.at("operation_id").get<std::string>();
                    if (plan.at("source_member") == member_) {
                        std::lock_guard<std::mutex> lock(replacementMutex_);
                        transferAccounts(id, true);
                    } else {
                        const auto path = directory_.parent_path() / "enrollment/replacement-target.json";
                        if (fs::exists(path)) { auto saved = readJson(path); if (saved.value("operation_id", "") == id && saved.value("phase", "") == "role_enabled") { saved["phase"] = "completed"; writeJson(path, saved); } }
                    }
                }
            } catch (const std::exception &) { /* Keep the last verified cached accounts if the source is offline. */ }
            for (int i = 0; i < 100 && !stopping_; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    void replacementAccounts(bool remote, const httplib::Request &request, httplib::Response &response)
    {
        const auto body = Json::parse(request.body);
        const auto proof = replacementAccountProof(remote, request, body);
        if (request.path == "/replacement-account-authority") { jsonReply(response, proof); return; }
        std::lock_guard<std::mutex> lock(replacementMutex_);
        const auto id = body.at("operation_id").get<std::string>();
        Json result;
        if (remote) {
            if (!proof.value("maintenance", false) && body.at("action") == "install") pauseAccountSync(id);
            result = accountCore(body);
        } else {
            if (proof.at("source") != true) throw ServiceError(409, "Restore accounts from the surviving source.");
            result = transferAccounts(id, proof.at("maintenance"));
        }
        if (replacementAccountProof(remote, request, body) != proof) throw ServiceError(409, "Account recovery authority changed during transfer.");
        jsonReply(response, result);
    }
    Json finalReplacementProof(const Json &plan) const
    {
        const auto id = plan.at("operation_id").get<std::string>();
        const auto workspace = localWorkspaceStatus();
        const auto hmi = plan.at("source_member") == member_ ? hmiLocal("snapshot-lock", {{"id", replacementHmiId(id)}}) : hmiLocal("catalog");
        const auto accounts = accountCore({{"operation_id", id}, {"action", "status"}});
        const bool ready = workspace.value("ready_for_takeover", false) && workspace.at("digest") == plan.at("restored_workspace_revision") &&
            hmi.at("revision") == plan.at("restored_hmi_revision") && accounts.at("digest") == plan.at("restored_accounts_digest") &&
            accounts.at("mode") == (plan.at("source_member") == member_ ? "local" : "central");
        return {{"ready", ready}, {"workspace", workspace.at("digest")}, {"hmi", hmi.at("revision")}, {"accounts", accounts.at("digest")}};
    }
    void replacementFinal(bool remote, const httplib::Request &request, httplib::Response &response)
    {
        auto body = Json::parse(request.body); body["action"] = "status";
        const auto proof = replacementAccountProof(remote, request, body);
        std::lock_guard<std::mutex> lock(replacementMutex_);
        const auto records = etcd_.records(); const auto plan = readWorkspacePlan(records.value(replacementKey, Json::object()));
        const auto phase = plan.value("phase", "");
        if (phase != "verifying" && phase != "admitting" && request.path != "/replacement-complete-cleanup") throw ServiceError(409, "Replacement is not awaiting final verification.");
        const auto id = body.at("operation_id").get<std::string>();
        if (request.path == "/replacement-complete-cleanup") {
            if (remote || phase != "completed" || proof.at("source") != true) throw ServiceError(409, "The replacement completion is not confirmed.");
            hmiLocal("snapshot-release", {{"id", replacementHmiId(id)}});
            writeJson(directory_.parent_path() / "enrollment/accounts.json", {{"cluster_identity", replacementSetupIdentity(directory_.parent_path())},
                {"source", member_}, {"source_address", hosts_.at(member_)}, {"shared_login_verified", true}});
            jsonReply(response, {{"ok", true}}); return;
        }
        if (request.path == "/replacement-admission-proof" || request.path == "/replacement-final-proof") {
            jsonReply(response, finalReplacementProof(plan)); return;
        }
        if (proof.at("source") != true) throw ServiceError(409, "Final verification must run on the surviving source.");
        const auto local = finalReplacementProof(plan);
        if (!local.value("ready", false)) { jsonReply(response, {{"ok", true}, {"ready", false}, {"accounts_changed", local.at("accounts") != plan.at("restored_accounts_digest")}}); return; }
        const auto target = requireSuccess(peer("POST", "/replacement-final-proof", body));
        if (!target.value("ready", false)) { jsonReply(response, {{"ok", true}, {"ready", false}, {"accounts_changed", target.at("accounts") != plan.at("restored_accounts_digest")}}); return; }
        const auto action = request.path == "/replacement-final-enable" ? "enable" : "prepare";
        const auto admitted = requireSuccess(peer("POST", "/replacement-admission", {{"operation_id", id}, {"action", action}}, {}, 30));
        if (replacementAccountProof(false, request, body) != proof) throw ServiceError(409, "Final replacement authority changed.");
        jsonReply(response, admitted);
    }
    void refreshReplacementAccounts(bool remote, const httplib::Request &request, httplib::Response &response)
    {
        if (!remote) {
            const auto token = readText(controlSocket_.parent_path() / "accounts-token");
            if (token.empty() || !constantEqual(request.get_header_value("X-OPCBridge-Enrollment"), token)) throw ServiceError(403, "Local account synchronization authorization is required.");
        }
        const auto plan = readWorkspacePlan(etcd_.records().value(replacementKey, Json::object()));
        if (plan.is_null() || plan.value("phase", "") != "completed") throw ServiceError(409, "Wait for replacement to complete before refreshing its account cache.");
        const auto id = plan.at("operation_id").get<std::string>();
        Json result;
        if (remote) {
            if (plan.at("source_member") != member_ || plan.at("failed_member") != other_ || Json::parse(request.body).value("operation_id", "") != id)
                throw ServiceError(409, "The account synchronization source changed.");
            std::lock_guard<std::mutex> lock(replacementMutex_);
            result = transferAccounts(id, true);
        } else {
            if (plan.at("source_member") != other_ || plan.at("failed_member") != member_) throw ServiceError(409, "This server already holds the source account directory.");
            // Do not hold the target mutex while the source pushes its update.
            result = requireSuccess(peer("POST", "/replacement-account-refresh", {{"operation_id", id}}, {}, 30));
        }
        if (!result.value("ready", false)) throw ServiceError(409, "Accounts changed during synchronization. Retry to confirm the cache.");
        jsonReply(response, result);
    }
    void handle(bool remote, const httplib::Request &request, httplib::Response &response)
    {
        try {
            if (remote) {
                std::unique_ptr<X509, decltype(&X509_free)> certificate(request.ssl ? SSL_get1_peer_certificate(const_cast<SSL *>(request.ssl)) : nullptr, X509_free);
                if (!enrolledCertificateAllowed(directory_, certificate.get(), other_)) { jsonReply(response, {{"ok", false}}, 403); return; }
            }
            if (request.method == "POST" && ((!remote && request.path == "/replacement-hmi-restore") || (remote && request.path == "/replacement-hmi-step"))) {
                replacementHmi(remote, request, response); return;
            }
            if (request.method == "POST" && ((!remote && (request.path == "/replacement-workspace-restore" || request.path == "/replacement-workspace-authority")) || (remote && request.path == "/replacement-workspace-step"))) {
                replacementWorkspace(remote, request, response); return;
            }
            if (request.method == "POST" && ((!remote && (request.path == "/replacement-account-authority" || request.path == "/replacement-accounts-restore")) || (remote && request.path == "/replacement-account-step"))) {
                replacementAccounts(remote, request, response); return;
            }
            if (request.method == "POST" && request.path == "/replacement-account-refresh") { refreshReplacementAccounts(remote, request, response); return; }
            if (request.method == "POST" && ((!remote && (request.path == "/replacement-final-verify" || request.path == "/replacement-final-enable" || request.path == "/replacement-admission-proof" || request.path == "/replacement-complete-cleanup")) || (remote && request.path == "/replacement-final-proof"))) {
                replacementFinal(remote, request, response); return;
            }
            if (remote && request.method == "GET" && request.path == "/identity-source-claim") {
                const auto records = etcd_.records();
                const auto replacement = readWorkspacePlan(records.value(replacementKey, Json::object()));
                if (!replacement.is_null() && replacementPending(records) && replacement.value("failed_member", "") == member_)
                    throw ServiceError(409, "The replacement account source has not completed restoration.");
                jsonReply(response, {{"ok", true}, {"member", member_}, {"cluster_identity", cluster_}, {"ready", true}}); return;
            }
            if (!remote && request.method == "POST" && request.path == "/identity-source-proof") {
                const auto token = readText(controlSocket_.parent_path() / "accounts-token");
                if (!constantEqual(request.get_header_value("X-OPCBridge-Enrollment"), token)) throw ServiceError(403, "Local identity synchronization authentication is required.");
                const auto address = Json::parse(request.body).at("source_address").get<std::string>();
                const auto records = etcd_.records();
                const auto replacement = readWorkspacePlan(records.value(replacementKey, Json::object()));
                if (!replacement.is_null() && replacement.value("failed_member", "") == other_ && replacement.value("failed_address", "") == address &&
                    (replacementPending(records) || (replacement.value("phase", "") == "completed" && replacement.value("replacement_address", "") != address)))
                    throw ServiceError(409, "The previous account source is being replaced. Keeping the cached accounts.");
                if (address != hosts_.at(other_)) { jsonReply(response, {{"ok", true}, {"required", false}}); return; }
                const auto proof = requireSuccess(peer("GET", "/identity-source-claim", nullptr, {}, 3));
                if (!proof.value("ready", false) || proof.value("member", "") != other_ || proof.value("cluster_identity", "") != cluster_)
                    throw ServiceError(409, "The redundant account source identity could not be confirmed.");
                jsonReply(response, {{"ok", true}, {"required", true}}); return;
            }
            if (remote && request.method == "POST" && request.path == "/recovery-fetch") {
                const auto result = unixRequest(controlSocket_, "POST", "/recovery-export", Json::object());
                jsonReply(response, result.body, result.status); return;
            }
            if (request.method == "POST" && request.path == "/hmi-sync-authority" && !remote) { hmiSyncAuthority(request, response); return; }
            if (request.method == "GET" && remote && (request.path == "/hmi-sync-catalog" || request.path == "/hmi-sync-file")) { hmiSyncSource(request, response); return; }
            if (request.method == "GET" && request.path == "/switchover-snapshot" && remote) { jsonReply(response, switchoverSnapshot()); return; }
            if (request.method == "GET" && request.path == "/switchover-proof" && !remote) { switchoverProof(request, response); return; }
            if (request.method == "POST" && request.path == "/switchover-request" && !remote) { switchoverRequest(request, response); return; }
            if (!remote && request.method == "POST" && request.path == "/control-runtime-proof") { controlRuntimeAuthorization(request, response); return; }
            if (remote && request.method == "GET" && request.path == "/control-workspace-status") {
                authorizeWorkspace(request); jsonReply(response, localWorkspaceStatus()); return;
            }
            if (request.path == "/control-merge-apply" || request.path == "/control-merge-step") { controlMergeApply(remote, request, response); return; }
            if (request.path.rfind("/control-merge-", 0) == 0) { controlMergePreview(remote, request, response); return; }
            if (request.path.rfind("/hmi-merge-", 0) == 0) {
                if ((request.method == "GET" && (request.path == "/hmi-merge-preview" || request.path == "/hmi-merge-catalog")) ||
                    (request.method == "POST" && (request.path == "/hmi-merge-apply" || request.path == "/hmi-merge-step"))) {
                    hmiMergeRequest(remote, request, response); return;
                }
                throw std::invalid_argument("Unsupported HMI setup action.");
            }
            if (request.body.size() > 16 * 1024 * 1024) throw std::invalid_argument("Peer request exceeds the size limit.");
            if (request.method == "POST") {
                const std::set<std::string> setupPaths{"/accounts-action", "/activation-check", "/activation-guard", "/activation-start", "/replacement-admission", "/witness-replacement-peer"};
                if (remote && setupPaths.count(request.path)) {
                    if (request.body.empty() || request.body.size() > 128 * 1024) throw std::invalid_argument("Invalid peer setup request.");
                    const auto result = unixRequest(controlSocket_, "POST", request.path, Json::parse(request.body));
                    jsonReply(response, result.body, result.status); return;
                }
                if (!remote && (request.path == "/workspace-plan" || request.path == "/workspace-commit" || request.path == "/workspace-complete")) {
                    workspacePlanRequest(request, response); return;
                }
                if (request.path == "/workspace-apply" || request.path == "/workspace-prepare" || request.path == "/workspace-install") {
                    workspaceApply(request, response, remote); return;
                }
                jsonReply(response, {{"ok", false}, {"error", "Unsupported peer action."}}, 404); return;
            }
            if (!remote && (request.path == "/workspace-plan" || request.path == "/workspace-authority")) { workspacePlanRequest(request, response); return; }
            if (request.method == "GET" && request.path == "/replacement-source-snapshot" && !remote) {
                const auto role = currentRole(etcd_);
                if (role.owner != member_) throw std::runtime_error("The replacement source must be the confirmed active server.");
                const auto workspace = localWorkspaceStatus();
                if (!workspace.value("ready_for_takeover", false)) throw std::runtime_error("Wait for the source Workspace apply to finish.");
                auto saved = catalog(); saved.erase("applied_revision");
                const auto identity = localCore("/auth/status").value("identity", Json::object());
                const Json snapshot{{"workspace", workspace.at("digest")}, {"workspace_saved", sha256(saved.dump())}, {"hmi", hmiSyncCatalog().at("revision")},
                    {"account_source", {{"mode", identity.value("mode", "local")}, {"url", identity.value("central_url", "")}}}};
                if (currentRole(etcd_) != role) throw std::runtime_error("The active source changed while reading its configuration.");
                jsonReply(response, snapshot); return;
            }
            if (request.path == "/workspace-revision" && remote) { jsonReply(response, localWorkspaceStatus()); return; }
            if (request.path == "/workspace-catalog" && remote) {
                auto result = catalog(); result["applied_revision"] = localWorkspaceDigest(); result["ok"] = true; result["complete"] = true;
                jsonReply(response, result); return;
            }
            if (request.path == "/workspace-preview" && !remote) {
                auto source = requireSuccess(peer("GET", "/workspace-catalog")); auto target = catalog();
                Json revisions{{other_, source.value("applied_revision", Json(nullptr))}, {member_, localWorkspaceDigest()}};
                source.erase("applied_revision"); source.erase("ok"); source.erase("complete");
                Json names = Json::object();
                if (fs::exists(directory_.parent_path() / "member-names.json")) names = readJson(directory_.parent_path() / "member-names.json");
                jsonReply(response, {{"source_peer", other_}, {"target_peer", member_}, {"target_host", hosts_.at(member_)},
                    {"cluster_identity", cluster_}, {"source", source}, {"target", target}, {"applied_revisions", revisions}, {"node_names", names}}); return;
            }
            if (request.path == "/summary") {
                if (!remote) { jsonReply(response, summary()); return; }
                const auto role = currentRole(etcd_);
                if (role.owner != other_) throw std::runtime_error("This peer is not the standby.");
                auto result = summary(); result["workspace_digest"] = localWorkspaceDigest();
                result["hmi_sync_protocol"] = 2; result["hmi_catalog_revision"] = hmiSyncCatalog().at("revision");
                if (currentRole(etcd_) != role) throw std::runtime_error("The active role changed.");
                jsonReply(response, result); return;
            }
            if (request.path == "/status") {
                const auto [path, digest] = screenRevision(request);
                const auto role = currentRole(etcd_);
                if (remote) {
                    if (role.owner != other_) throw std::runtime_error("This peer is not the standby.");
                    const auto catalog = hmiSyncCatalog(); const auto key = "screens/" + path;
                    const auto &base = catalog.at("sync_base").at("files");
                    const auto change = hmiSyncDecision(base.contains(key), base.value(key, Json(nullptr)), catalog.at("files").value(key, Json(nullptr)), digest);
                    if (currentRole(etcd_) != role) throw std::runtime_error("Active role changed.");
                    jsonReply(response, {{"revision", role.revision}, {"state", change == "match" ? "synced" : change == "copy" ? "pending" : "conflict"}});
                } else {
                    if (role.owner != member_) { jsonReply(response, {{"state", "unavailable"}}); return; }
                    if (localDigest(path) != digest) { jsonReply(response, {{"state", "superseded"}}); return; }
                    const auto result = requireSuccess(peer("GET", "/status?path=" + urlEncode(path) + "&revision=" + digest));
                    jsonReply(response, {{"state", result.at("revision") == role.revision && currentRole(etcd_) == role ? result.at("state") : Json("pending")}});
                }
                return;
            }
            if (remote && (request.path == "/api/screens" || request.path == "/api/screens/file")) {
                const auto role = currentRole(etcd_);
                if (role.owner != member_) throw std::runtime_error("This peer is not active.");
                Json payload;
                if (request.path == "/api/screens") payload = inventory();
                else {
                    const auto path = request.get_param_value("path"); const auto listing = inventory();
                    if (!listing.contains(path)) { jsonReply(response, {{"ok", false}}, 404); return; }
                    payload = {{"path", path}, {"raw", screenContent(requireSuccess(loopbackRequest(hmiPort_, "GET", filePath(path))), path)}};
                }
                if (currentRole(etcd_) != role) throw std::runtime_error("Active role changed.");
                Json result{{"revision", role.revision}, {"data", payload}};
                if (request.path == "/api/screens") result["workspace_digest"] = localWorkspaceDigest();
                jsonReply(response, result); return;
            }
            jsonReply(response, {{"ok", false}, {"error", "Unsupported peer endpoint."}}, 404);
        } catch (const HmiSyncRetry &error) { jsonReply(response, {{"ok", false}, {"code", "hmi_sync_retry"}, {"error", error.what()}}, 409); }
        catch (const ServiceError &error) { jsonReply(response, {{"ok", false}, {"error", error.what()}}, error.status); }
        catch (const Json::exception &) { jsonReply(response, {{"ok", false}, {"error", "Invalid peer request."}}, 400); }
        catch (const std::invalid_argument &error) { jsonReply(response, {{"ok", false}, {"error", error.what()}}, 400); }
        catch (const std::exception &error) { jsonReply(response, {{"ok", false}, {"error", error.what()}}, 409); }
    }

    void monitorMembers()
    {
        while (!stopping_) {
            Json health = nullptr;
            try {
                Json names = Json::object();
                try { names = readJson("/etc/opcbridge-quorum/member-names.json"); } catch (const std::exception &) {}
                health = Json::array();
                for (const auto &host : hosts_.items()) {
                    bool available = false;
                    try { available = quorumMemberAvailable(directory_, host.value(), host.key()); } catch (const std::exception &) {}
                    health.push_back({{"member", host.key()},
                        {"hostname", names.value(host.key(), host.key() == "witness" ? std::string("Witness") : host.value().get<std::string>())},
                        {"healthy", available}});
                }
            } catch (const std::exception &) {}
            {
                std::lock_guard<std::mutex> lock(summaryMutex_);
                memberHealth_ = health; membersSampled_ = std::chrono::steady_clock::now();
            }
            Json readiness{{"ready", false}, {"reason", "Standby readiness could not be verified."}};
            try { readiness = switchoverReadiness(); } catch (const std::exception &) {}
            { std::lock_guard<std::mutex> lock(summaryMutex_); readiness_ = readiness; readinessSampled_ = std::chrono::steady_clock::now(); }
            for (int i = 0; i < 100 && !stopping_; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    void synchronizeRecovery()
    {
        const auto status = unixRequest(controlSocket_, "POST", "/recovery-status", Json::object());
        if (status.status == 200 && status.body.value("ready", false)) return;
        const auto result = peer("POST", "/recovery-fetch", Json::object(), {}, 3);
        if (result.status != 200 || !result.body.contains("material")) return;
        requireSuccess(unixRequest(controlSocket_, "POST", "/recovery-install", result.body.at("material")));
    }
    void synchronize()
    {
        std::int64_t lastSync = 0;
        Json lastMatching = nullptr;
        int recoveryRetry = 0;
        while (!stopping_) {
            if (recoveryRetry-- <= 0) {
                try { synchronizeRecovery(); } catch (const std::exception &) {}
                recoveryRetry = 30;
            }
            ActiveRole role; bool quorum = false;
            try {
                std::lock_guard<std::mutex> screenLock(screenMutex_);
                role = currentRole(etcd_); quorum = true;
                try { refreshSwitchResult(role); } catch (const std::exception &) {}
                if (replacementPending(etcd_.records()) || hmiMergePending()) {
                    publish(makeSummary(true, role, summary().value("standby_reachable", Json(nullptr)), "pending", lastSync));
                } else
                if (role.owner == other_) {
                    migrateHmiHistory(role);
                    publish(synchronizeHmi(role, lastSync, lastMatching));
                } else if (role.owner == member_) {
                    migrateHmiHistory(role);
                    const auto result = requireSuccess(peer("GET", "/summary"));
                    const auto own = hmiSyncCatalog();
                    const auto fresh = currentRole(etcd_);
                    const bool confirmed = fresh == role && result.at("revision") == role.revision && result.value("hmi_sync_protocol", 0) == 2;
                    auto state = confirmed ? result.value("screen_sync_state", "unknown") : "unknown";
                    if (state == "synced" && result.value("hmi_catalog_revision", Json(nullptr)) != own.at("revision")) state = "pending";
                    if (state == "synced") {
                        if (!hmiHistoryMatches(own)) hmiLocal("sync-ack", {{"revision", own.at("revision")}, {"epoch", syncEpoch(role)}});
                        lastSync = std::max(lastSync, result.at("last_sync_time_ms").get<std::int64_t>());
                    }
                    publish(makeSummary(true, fresh, fresh == role, state, lastSync,
                        confirmed ? workspaceState(localWorkspaceDigest(), result.value("workspace_digest", Json(nullptr))) : "unknown"));
                } else publish(makeSummary(true, role, false, "unknown", lastSync));
            } catch (const HmiSyncRetry &) { publish(makeSummary(quorum, role, nullptr, "pending", lastSync)); }
            catch (const std::exception &) { publish(makeSummary(quorum, role, false, "unknown", lastSync)); }
            for (int i = 0; i < 30 && !stopping_; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    fs::path directory_, controlSocket_, roleStatusPath_ = "/run/opcbridge-redundancy-role/status.json";
    NativeEtcd etcd_;
    std::mutex controlApplyMutex_;
    std::atomic<bool> controlRunActive_{false};
    std::mutex controlParticipantMutex_;
    int hmiPort_, corePort_, scadaPort_ = 3010, flowPort_ = 8098;
    int remotePort_ = -1, statusPort_ = -1, peerPort_ = 2381;
    std::string member_, other_, cluster_;
    Json hosts_, legacyRevisions_ = Json::object(), summary_, memberHealth_ = nullptr, readiness_ = Json::object(), switchResult_ = nullptr;
    std::chrono::steady_clock::time_point readinessSampled_{};
    std::chrono::steady_clock::time_point membersSampled_{};
    bool legacyHistory_ = false;
    mutable std::once_flag hmiInitialized_;
    mutable std::mutex summaryMutex_, lifecycleMutex_, screenMutex_, switchMutex_, replacementMutex_;
    std::chrono::steady_clock::time_point sampled_ = std::chrono::steady_clock::now();
    std::atomic<bool> stopping_{false};
    std::unique_ptr<httplib::Server> local_;
    std::unique_ptr<httplib::SSLServer> remote_;
};
} // namespace opcbridge::redundancy
