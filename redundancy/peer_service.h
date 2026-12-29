#pragma once
#include "setup_coordinator.h"
#include "native_etcd.h"
#include <atomic>

namespace opcbridge::redundancy {
inline Json quorumMemberHealth(const Json &hosts, const Json &names, const Json &rows)
{
    if (!rows.is_array()) throw std::invalid_argument("Invalid member health response.");
    Json health = Json::array();
    for (const auto &host : hosts.items()) {
        const auto endpoint = "https://" + host.value().get<std::string>() + ":2379";
        Json healthy = nullptr;
        for (const auto &row : rows) if (row.value("endpoint", "") == endpoint && row.contains("health") && row["health"].is_boolean()) healthy = row["health"];
        health.push_back({{"member", host.key()}, {"hostname", names.value(host.key(), host.key() == "witness" ? std::string("Witness") : host.value().get<std::string>())}, {"healthy", healthy}});
    }
    return health;
}
class PeerService {
public:
    PeerService(fs::path directory, fs::path controlSocket, int hmiPort = 3000, int corePort = 8080, std::function<Json()> records = {})
        : directory_(std::move(directory)), controlSocket_(std::move(controlSocket)), etcd_(directory_, std::move(records)), hmiPort_(hmiPort), corePort_(corePort)
    {
        const auto config = readJson(directory_ / "etcd.json");
        member_ = config.at("name");
        if (member_ != "peer1" && member_ != "peer2") throw std::invalid_argument("Run the peer service on OPCBridge peers only.");
        other_ = member_ == "peer1" ? "peer2" : "peer1";
        hosts_ = members(config);
        cluster_ = sha256(readText(directory_ / "ca.crt"));
        if (fs::exists(directory_ / "screen-sync-revisions.json")) revisions_ = readJson(directory_ / "screen-sync-revisions.json");
        if (!revisions_.is_object()) throw std::invalid_argument("Invalid saved screen synchronization state.");
        for (const auto &revision : revisions_) if (!revision.is_string()) throw std::invalid_argument("Invalid saved screen synchronization state.");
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
            server.set_read_timeout(110); server.set_write_timeout(110); server.set_payload_max_length(16 * 1024 * 1024);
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
    static std::string decision(const Json &previous, const Json &local, const Json &remote)
    { return local == remote ? "match" : local == previous ? "copy" : "conflict"; }
    void remember(const std::string &path, const Json &digest)
    {
        std::lock_guard<std::mutex> lock(revisionsMutex_);
        if (revisions_.value(path, Json(nullptr)) != digest) {
            auto updated = revisions_; updated[path] = digest;
            writeJson(directory_ / "screen-sync-revisions.json", updated); revisions_ = std::move(updated);
        }
    }
    Json previousDigest(const std::string &path) const
    { std::lock_guard<std::mutex> lock(revisionsMutex_); return revisions_.value(path, Json(nullptr)); }
    static Json makeSummary(bool quorum = false, const ActiveRole &role = {}, bool reachable = false,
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
        return result;
    }
    static std::string workspaceState(const Json &local, const Json &remote)
    {
        static const std::regex digest("[0-9a-f]{64}");
        if (!local.is_string() || !remote.is_string() || !std::regex_match(local.get<std::string>(), digest) || !std::regex_match(remote.get<std::string>(), digest)) return "unknown";
        return local == remote ? "matches" : "differs";
    }
    void authorizeWorkspace(const httplib::Request &request) const
    {
        const auto cookie = request.get_header_value("Cookie");
        if (!std::regex_match(cookie, std::regex("OPCBRIDGE_ADMIN_TOKEN=r1-[0-9a-f]{64}")))
            throw ServiceError(403, "Sign in again through the shared IP.");
        const auto result = requireSuccess(loopbackRequest(corePort_, "GET", "/auth/status", nullptr, {{"Cookie", cookie}}, 5));
        const auto user = result.value("user", Json(nullptr));
        if (!result.value("user_logged_in", false) || !user.is_object() || !user.contains("permissions"))
            throw ServiceError(403, "Workspace editing permission is required.");
        const auto &permissions = user.at("permissions");
        if (std::find(permissions.begin(), permissions.end(), Json("opcbridge.edit_config")) == permissions.end())
            throw ServiceError(403, "Workspace editing permission is required.");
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
                auto result = summary(); result["workspace_digest"] = localWorkspaceDigest(); jsonReply(response, result); return;
            }
            if (request.path == "/status") {
                const auto [path, digest] = screenRevision(request);
                const auto role = currentRole(etcd_);
                if (remote) {
                    if (role.owner != other_) throw std::runtime_error("This peer is not the standby.");
                    const auto change = decision(previousDigest(path), localDigest(path), digest);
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
        } catch (const ServiceError &error) { jsonReply(response, {{"ok", false}, {"error", error.what()}}, error.status); }
        catch (const Json::exception &) { jsonReply(response, {{"ok", false}, {"error", "Invalid peer request."}}, 400); }
        catch (const std::invalid_argument &error) { jsonReply(response, {{"ok", false}, {"error", error.what()}}, 400); }
        catch (const std::exception &error) { jsonReply(response, {{"ok", false}, {"error", error.what()}}, 409); }
    }

    void monitorMembers()
    {
        while (!stopping_) {
            Json health = nullptr;
            try {
                std::string endpoints;
                for (const auto &host : hosts_.items()) {
                    if (!endpoints.empty()) endpoints += ",";
                    endpoints += "https://" + host.value().get<std::string>() + ":2379";
                }
                const auto response = command({"etcdctl", "--endpoints=" + endpoints,
                    "--cacert=" + (directory_ / "ca.crt").string(), "--cert=" + (directory_ / "member.crt").string(),
                    "--key=" + (directory_ / "member.key").string(), "--dial-timeout=1s", "--command-timeout=2s",
                    "--write-out=json", "endpoint", "health"}, {}, {}, std::chrono::seconds(8));
                // etcdctl returns a failure exit code when one member is down; retain its per-endpoint results.
                const auto rows = Json::parse(response.output);
                Json names = Json::object();
                try { names = readJson("/etc/opcbridge-quorum/member-names.json"); } catch (const std::exception &) {}
                health = quorumMemberHealth(hosts_, names, rows);
            } catch (const std::exception &) {}
            {
                std::lock_guard<std::mutex> lock(summaryMutex_);
                memberHealth_ = health; membersSampled_ = std::chrono::steady_clock::now();
            }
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
                role = currentRole(etcd_); quorum = true;
                if (role.owner == other_) {
                    const auto payload = requireSuccess(peer("GET", "/api/screens"));
                    if (payload.at("revision") != role.revision) throw std::runtime_error("Active role changed.");
                    const auto current = payload.at("data"), local = inventory();
                    bool conflict = false;
                    for (const auto &entry : local.items()) if (!current.contains(entry.key())) conflict = true;
                    for (const auto &entry : current.items()) {
                        const auto existing = local.value(entry.key(), Json(nullptr));
                        const auto change = decision(previousDigest(entry.key()), existing, entry.value());
                        if (change == "match") { remember(entry.key(), entry.value()); continue; }
                        if (change == "conflict") { conflict = true; continue; }
                        publish(makeSummary(true, role, true, conflict ? "conflict" : "pending", lastSync));
                        const auto content = requireSuccess(peer("GET", filePath(entry.key())));
                        const auto raw = screenContent(content.at("data"), entry.key());
                        if (content.at("revision") != role.revision || sha256(raw) != entry.value() ||
                            localDigest(entry.key()) != existing || currentRole(etcd_) != role)
                            throw std::runtime_error("Active role or screen changed.");
                        requireSuccess(loopbackRequest(hmiPort_, "PUT", filePath(entry.key()), {{"raw", raw}}));
                        remember(entry.key(), entry.value());
                    }
                    if (currentRole(etcd_) != role) throw std::runtime_error("Active role changed.");
                    if (!conflict && current != lastMatching) { lastMatching = current; lastSync = wallTimeMillis(); }
                    publish(makeSummary(true, role, true, conflict ? "conflict" : "synced", lastSync,
                        workspaceState(localWorkspaceDigest(), payload.value("workspace_digest", Json(nullptr)))));
                } else if (role.owner == member_) {
                    const auto result = requireSuccess(peer("GET", "/summary"));
                    const auto fresh = currentRole(etcd_);
                    const bool confirmed = fresh == role && result.at("revision") == role.revision;
                    if (confirmed) lastSync = std::max(lastSync, result.at("last_sync_time_ms").get<std::int64_t>());
                    publish(makeSummary(true, fresh, fresh == role, confirmed ? result.at("screen_sync_state").get<std::string>() : "unknown",
                        lastSync, confirmed ? workspaceState(localWorkspaceDigest(), result.value("workspace_digest", Json(nullptr))) : "unknown"));
                } else publish(makeSummary(true, role, false, "unknown", lastSync));
            } catch (const std::exception &) { publish(makeSummary(quorum, role, false, "unknown", lastSync)); }
            for (int i = 0; i < 30 && !stopping_; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    fs::path directory_, controlSocket_;
    NativeEtcd etcd_;
    int hmiPort_, corePort_;
    int remotePort_ = -1, statusPort_ = -1, peerPort_ = 2381;
    std::string member_, other_, cluster_;
    Json hosts_, revisions_ = Json::object(), summary_, memberHealth_ = nullptr;
    std::chrono::steady_clock::time_point membersSampled_{};
    mutable std::mutex revisionsMutex_, summaryMutex_, lifecycleMutex_;
    std::chrono::steady_clock::time_point sampled_ = std::chrono::steady_clock::now();
    std::atomic<bool> stopping_{false};
    std::unique_ptr<httplib::Server> local_;
    std::unique_ptr<httplib::SSLServer> remote_;
};
} // namespace opcbridge::redundancy
