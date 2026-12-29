#pragma once
#include "setup_coordinator.h"
#include "native_etcd.h"
#include "switchover.h"
#include "hmi_sync.h"
#include <atomic>

namespace opcbridge::redundancy {
inline bool quorumMemberAvailable(const fs::path &directory, const std::string &address,
                                  const std::string &member, int port = 2380)
{
    httplib::SSLClient client(address, port, (directory / "member.crt").string(), (directory / "member.key").string());
    client.set_ca_cert_path((directory / "ca.crt").string());
    client.set_server_certificate_verifier([member](SSL *connection) {
        std::unique_ptr<X509, decltype(&X509_free)> certificate(SSL_get1_peer_certificate(connection), X509_free);
        return certificateCommonName(certificate.get()) == member ? httplib::NoDecisionMade : httplib::CertificateRejected;
    });
    // The client API is loopback-only. Probe etcd's read-only peer version endpoint.
    const auto response = httpRequest(client, "GET", "/version", nullptr, {}, 2, 4096);
    return response.status == 200 && response.body.contains("etcdserver") &&
        response.body["etcdserver"].is_string() && !response.body["etcdserver"].get<std::string>().empty();
}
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
    void listen()
    {
        if (!remote_ || !local_) throw std::runtime_error("Peer service is not bound.");
        std::thread localThread([&] { local_->listen_after_bind(); });
        std::thread syncThread([&] { synchronize(); });
        std::thread healthThread([&] { monitorMembers(); });
        remote_->listen_after_bind();
        stop(); localThread.join(); syncThread.join(); healthThread.join();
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
        const auto previous = rows.value(hmiPlanKey, Json::object());
        if (!etcd_.transaction({"mod(\"" + std::string(activeRoleKey) + "\") = \"" + std::to_string(role.revision) + "\"",
                "mod(\"" + std::string(hmiPlanKey) + "\") = \"" + std::to_string(recordRevision(previous)) + "\""},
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
        if (action == "catalog" || action == "sync-catalog") std::call_once(hmiInitialized_, [&] { requireSuccess(loopbackRequest(hmiPort_, "GET", "/api/screens")); });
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
        client.set_server_certificate_verifier([expected](SSL *connection) {
            std::unique_ptr<X509, decltype(&X509_free)> certificate(SSL_get1_peer_certificate(connection), X509_free);
            return certificateCommonName(certificate.get()) == expected ? httplib::NoDecisionMade : httplib::CertificateRejected;
        });
        const auto result = httpRequest(client, body.is_null() ? "GET" : "POST", path, body,
            {{"Cookie", cookie}}, 50, 56 * 1024 * 1024);
        if (result.status == 409) checkHmiRetry(result.body);
        return requireSuccess(result);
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
            if (!choices.is_object() || choices.empty() || choices.size() > 20000) throw std::invalid_argument("Choose at least one HMI screen.");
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
            if (!hasScreen) throw std::invalid_argument("Choose at least one screen.");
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
    void handle(bool remote, const httplib::Request &request, httplib::Response &response)
    {
        try {
            if (remote) {
                std::unique_ptr<X509, decltype(&X509_free)> certificate(request.ssl ? SSL_get1_peer_certificate(const_cast<SSL *>(request.ssl)) : nullptr, X509_free);
                if (certificateCommonName(certificate.get()) != other_) { jsonReply(response, {{"ok", false}}, 403); return; }
            }
            if (request.method == "POST" && request.path == "/hmi-sync-authority" && !remote) { hmiSyncAuthority(request, response); return; }
            if (request.method == "GET" && remote && (request.path == "/hmi-sync-catalog" || request.path == "/hmi-sync-file")) { hmiSyncSource(request, response); return; }
            if (request.method == "GET" && request.path == "/switchover-snapshot" && remote) { jsonReply(response, switchoverSnapshot()); return; }
            if (request.method == "GET" && request.path == "/switchover-proof" && !remote) { switchoverProof(request, response); return; }
            if (request.method == "POST" && request.path == "/switchover-request" && !remote) { switchoverRequest(request, response); return; }
            if (request.path.rfind("/hmi-merge-", 0) == 0) {
                if ((request.method == "GET" && (request.path == "/hmi-merge-preview" || request.path == "/hmi-merge-catalog")) ||
                    (request.method == "POST" && (request.path == "/hmi-merge-apply" || request.path == "/hmi-merge-step"))) {
                    hmiMergeRequest(remote, request, response); return;
                }
                throw std::invalid_argument("Unsupported HMI setup action.");
            }
            if (request.body.size() > 16 * 1024 * 1024) throw std::invalid_argument("Peer request exceeds the size limit.");
            if (request.method == "POST") {
                const std::set<std::string> setupPaths{"/accounts-action", "/activation-check", "/activation-guard", "/activation-start"};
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
    void synchronize()
    {
        std::int64_t lastSync = 0;
        Json lastMatching = nullptr;
        while (!stopping_) {
            ActiveRole role; bool quorum = false;
            try {
                std::lock_guard<std::mutex> screenLock(screenMutex_);
                role = currentRole(etcd_); quorum = true;
                try { refreshSwitchResult(role); } catch (const std::exception &) {}
                if (hmiMergePending()) {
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
    int hmiPort_, corePort_;
    int remotePort_ = -1, statusPort_ = -1, peerPort_ = 2381;
    std::string member_, other_, cluster_;
    Json hosts_, legacyRevisions_ = Json::object(), summary_, memberHealth_ = nullptr, readiness_ = Json::object(), switchResult_ = nullptr;
    std::chrono::steady_clock::time_point readinessSampled_{};
    std::chrono::steady_clock::time_point membersSampled_{};
    bool legacyHistory_ = false;
    mutable std::once_flag hmiInitialized_;
    mutable std::mutex summaryMutex_, lifecycleMutex_, screenMutex_, switchMutex_;
    std::chrono::steady_clock::time_point sampled_ = std::chrono::steady_clock::now();
    std::atomic<bool> stopping_{false};
    std::unique_ptr<httplib::Server> local_;
    std::unique_ptr<httplib::SSLServer> remote_;
};
} // namespace opcbridge::redundancy
