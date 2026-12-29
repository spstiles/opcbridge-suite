#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "../../redundancy/peer_service.h"
#include <iostream>

using namespace opcbridge::redundancy;
static int checks = 0;
void check(bool condition) { ++checks; if (!condition) throw std::runtime_error("Peer service check failed: " + std::to_string(checks)); }
template<class Function> void rejected(Function function) { bool failed = false; try { function(); } catch (const std::exception &) { failed = true; } check(failed); }

struct LocalApplication {
    httplib::Server server;
    std::thread thread;
    std::mutex mutex;
    std::map<std::string, std::string> screens;
    std::atomic<int> writes{0};
    std::map<std::string, std::string> images;
    std::string startup;
    Json mergeJobs = Json::object();
    Json syncBase{{"files", Json::object()}, {"startup_known", false}, {"startup", ""}};
    std::atomic<bool> failMergeInstall{false}, failMergeSeal{false}, allowWrites{true}, operatorOnly{false};
    Json mergeCatalog() const {
        Json files = Json::object();
        for (const auto &entry : screens) files["screens/" + entry.first] = sha256(entry.second);
        for (const auto &entry : images) files["images/" + entry.first] = sha256(entry.second);
        Json manifest{{"files", files}, {"startup", startup}}; manifest["revision"] = sha256(manifest.dump()); return manifest;
    }
    int port = 0;
    LocalApplication()
    {
        server.set_payload_max_length(56 * 1024 * 1024);
        server.Get("/api/screens", [&](const auto &, auto &response) {
            std::lock_guard<std::mutex> lock(mutex); Json list = Json::array();
            for (const auto &entry : screens) list.push_back({{"path", entry.first}});
            jsonReply(response, {{"screens", list}});
        });
        server.Get("/api/screens/file", [&](const auto &request, auto &response) {
            const auto path = request.get_param_value("path"); std::lock_guard<std::mutex> lock(mutex);
            if (!screens.count(path)) { jsonReply(response, {{"ok", false}}, 404); return; }
            jsonReply(response, {{"path", path}, {"raw", screens.at(path)}});
        });
        server.Put("/api/screens/file", [&](const auto &request, auto &response) {
            const auto body = Json::parse(request.body); std::lock_guard<std::mutex> lock(mutex);
            screens[request.get_param_value("path")] = body.at("raw"); ++writes;
            jsonReply(response, {{"ok", true}});
        });
        server.Get("/workspace/config", [&](const auto &, auto &response) {
            jsonReply(response, {{"ok", true}, {"complete", true}, {"connections", Json::array()}, {"tags", Json::array()}});
        });
        server.Get("/redundancy/workspace-revision", [&](const auto &, auto &response) {
            jsonReply(response, {{"digest", std::string(64, 'a')}, {"ready_for_takeover", true}});
        });
        server.Get("/auth/status", [&](const auto &request, auto &response) {
            const bool valid = request.get_header_value("Cookie") == "OPCBRIDGE_ADMIN_TOKEN=r1-" + std::string(64, 'b');
            auto permissions = valid && !operatorOnly ? Json::array({"opcbridge.edit_config", "hmi.edit_screens"}) : Json::array();
            if (valid && allowWrites) permissions.push_back("opcbridge.write_tags");
            jsonReply(response, {{"ok", true}, {"user_logged_in", valid}, {"user", {{"username", "admin"}, {"permissions", permissions}}}});
        });
        server.Post("/redundancy/workspace-prepare", [&](const auto &request, auto &response) {
            if (request.get_header_value("Cookie") != "OPCBRIDGE_ADMIN_TOKEN=r1-" + std::string(64, 'b')) { jsonReply(response, {{"ok", false}}, 403); return; }
            jsonReply(response, {{"ok", true}, {"candidate_revision", std::string(64, 'c')}});
        });
        server.Get("/api/redundancy-merge/catalog", [&](const auto &request, auto &response) {
            if (request.get_header_value("X-OPCBridge-Redundancy-Token") != "test-capability") { jsonReply(response, {{"error", "token"}}, 403); return; }
            std::lock_guard<std::mutex> lock(mutex); jsonReply(response, mergeCatalog());
        });
        server.Get("/api/redundancy-merge/sync-catalog", [&](const auto &, auto &response) {
            std::lock_guard<std::mutex> lock(mutex); auto result = mergeCatalog(); result["sync_base"] = syncBase; jsonReply(response, result);
        });
        server.Get("/api/redundancy-merge/file", [&](const auto &request, auto &response) {
            std::lock_guard<std::mutex> lock(mutex);
            const auto key = request.get_param_value("path");
            const auto raw = key.rfind("screens/", 0) == 0 ? screens.at(key.substr(8)) : images.at(key.substr(7));
            if (sha256(raw) != request.get_param_value("digest")) { jsonReply(response, {{"error", "Source changed"}}, 409); return; }
            jsonReply(response, {{"data", base64Encode(raw)}, {"digest", sha256(raw)}});
        });
        server.Post("/api/redundancy-merge/.*", [&](const auto &request, auto &response) {
            std::lock_guard<std::mutex> lock(mutex);
            const Json body = Json::parse(request.body);
            const auto action = request.path.substr(std::string("/api/redundancy-merge/").size());
            if (action.rfind("sync-", 0) == 0) {
                if (action == "sync-import") {
                    for (const auto &entry : body.at("files").items()) if (!syncBase["files"].contains(entry.key())) syncBase["files"][entry.key()] = entry.value();
                } else if (action == "sync-ack") {
                    const auto current = mergeCatalog();
                    if (current.at("revision") != body.at("revision")) { jsonReply(response, {{"error", "Stale HMI collection"}}, 409); return; }
                    for (const auto &key : hmiSyncPaths(current.at("files"), Json::object(), syncBase.at("files"))) syncBase["files"][key] = current.at("files").value(key, Json(nullptr));
                    syncBase["startup_known"] = true; syncBase["startup"] = startup;
                } else if (action == "sync-file") {
                    const auto key = body.at("path").get<std::string>();
                    const auto current = mergeCatalog().at("files").value(key, Json(nullptr));
                    if (current != body.at("expected")) { jsonReply(response, {{"error", "Concurrent HMI edit"}}, 409); return; }
                    const auto decision = hmiSyncDecision(syncBase.at("files").contains(key), syncBase.at("files").value(key, Json(nullptr)), current, body.at("digest"));
                    if (decision == "conflict") { jsonReply(response, {{"state", "conflict"}}); return; }
                    auto &files = key.rfind("screens/", 0) == 0 ? screens : images;
                    const auto file = key.substr(key.rfind("screens/", 0) == 0 ? 8 : 7);
                    if (body.at("digest").is_null()) files.erase(file);
                    else {
                        const auto raw = base64Decode(body.at("data"));
                        if (sha256(raw) != body.at("digest")) { jsonReply(response, {{"error", "Hash mismatch"}}, 409); return; }
                        files[file] = raw;
                    }
                    if (key.rfind("screens/", 0) == 0) ++writes;
                    syncBase["files"][key] = body.at("digest");
                } else if (action == "sync-startup") {
                    if (startup != body.at("expected")) { jsonReply(response, {{"error", "Concurrent startup edit"}}, 409); return; }
                    if (hmiSyncDecision(syncBase.value("startup_known", false), syncBase.at("startup"), startup, body.at("startup"), true) == "conflict") { jsonReply(response, {{"state", "conflict"}}); return; }
                    startup = body.at("startup"); syncBase["startup_known"] = true; syncBase["startup"] = startup;
                }
                jsonReply(response, {{"state", "synced"}}); return;
            }
            const auto id = body.at("id").get<std::string>();
            if (action == "prepare") {
                if (body.at("expected") != mergeCatalog().at("revision")) { jsonReply(response, {{"error", "Stale preview"}}, 409); return; }
                mergeJobs[id] = {{"manifest", body.at("manifest")}, {"files", Json::object()}, {"phase", "staging"}};
            } else if (action == "cancel") { mergeJobs.erase(id); }
            else if (action == "release" && !mergeJobs.contains(id)) { jsonReply(response, {{"ok", true}}); return; }
            else {
                auto &job = mergeJobs.at(id);
                if (action == "stage") {
                    const auto key = body.at("path").get<std::string>();
                    const auto raw = base64Decode(body.at("data"));
                    if (sha256(raw) != job.at("manifest").at("files").at(key)) { jsonReply(response, {{"error", "Hash mismatch"}}, 409); return; }
                    job["files"][key] = raw;
                } else if (action == "seal") {
                    if (failMergeSeal.exchange(false)) { jsonReply(response, {{"error", "Simulated preparation failure"}}, 409); return; }
                    if (job.at("files").size() != job.at("manifest").at("files").size()) { jsonReply(response, {{"error", "Missing file"}}, 409); return; }
                    job["phase"] = "prepared";
                } else if (action == "install") {
                    if (failMergeInstall.exchange(false)) { jsonReply(response, {{"error", "Simulated interrupted install"}}, 503); return; }
                    screens.clear(); images.clear();
                    for (const auto &entry : job.at("files").items()) {
                        if (entry.key().rfind("screens/", 0) == 0) screens[entry.key().substr(8)] = entry.value();
                        else images[entry.key().substr(7)] = entry.value();
                    }
                    startup = job.at("manifest").at("startup"); job["phase"] = "applied";
                    jsonReply(response, {{"ok", true}, {"phase", "applied"}, {"revision", mergeCatalog().at("revision")}}); return;
                } else if (action == "finish") { job["phase"] = "verified"; }
                else if (action == "release") { if (job["phase"] != "complete") { syncBase = job.at("manifest"); syncBase["startup_known"] = true; } job["phase"] = "complete"; }
                else { jsonReply(response, {{"error", "Unknown step"}}, 404); return; }
            }
            jsonReply(response, {{"ok", true}});
        });
        port = server.bind_to_any_port("127.0.0.1");
        if (port <= 0) throw std::runtime_error("Cannot bind local application fixture");
        thread = std::thread([&] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    void set(const std::string &path, const std::string &raw) { std::lock_guard<std::mutex> lock(mutex); screens[path] = raw; }
    std::string get(const std::string &path) { std::lock_guard<std::mutex> lock(mutex); return screens.count(path) ? screens.at(path) : ""; }
    ~LocalApplication() { server.stop(); if (thread.joinable()) thread.join(); }
};

void eventually(const std::function<bool()> &condition, const std::string &label = "native synchronization")
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    while (!condition()) {
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("Timed out waiting for " + label);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ++checks;
}

int main()
{
    fs::path temporary;
    std::unique_ptr<PeerService> first, second;
    std::thread firstThread, secondThread, controlThread;
    httplib::Server control;
    std::unique_ptr<LocalApplication> applicationA, applicationB;
    std::atomic<bool> quorum{true};
    const auto finish = [&] {
        if (first) first->stop();
        if (second) second->stop();
        if (firstThread.joinable()) firstThread.join();
        if (secondThread.joinable()) secondThread.join();
        control.stop(); if (controlThread.joinable()) controlThread.join();
        applicationA.reset(); applicationB.reset();
        if (!temporary.empty()) fs::remove_all(temporary);
    };
    try {
        auto pattern = (fs::temp_directory_path() / "opcbridge-native-peer-XXXXXX").string();
        std::vector<char> buffer(pattern.begin(), pattern.end()); buffer.push_back('\0');
        if (!mkdtemp(buffer.data())) throw std::runtime_error("Could not create test directory");
        temporary = buffer.data();
        initializeNativeCluster(temporary / "cluster", {"192.0.2.1", "192.0.2.2", "192.0.2.3"});
        const auto cluster = temporary / "cluster";
        const auto secondBundle = cluster / "peer2";
        {
            httplib::SSLServer quorumPeer((secondBundle / "member.crt").c_str(), (secondBundle / "member.key").c_str(), (secondBundle / "ca.crt").c_str());
            SSL_CTX_set_verify(quorumPeer.ssl_context(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
            std::atomic<bool> validVersion{true};
            quorumPeer.Get("/version", [&](const auto &, auto &response) { jsonReply(response, validVersion ? Json{{"etcdserver", "3.5.17"}, {"etcdcluster", "3.5.0"}} : Json::object()); });
            const int peerPort = quorumPeer.bind_to_any_port("127.0.0.1");
            check(peerPort > 0);
            std::thread versionThread([&] { quorumPeer.listen_after_bind(); });
            bool available = false, wrongIdentityRejected = false, invalidVersionRejected = false;
            try {
                available = quorumMemberAvailable(cluster / "peer1", "127.0.0.1", "peer2", peerPort);
                try { quorumMemberAvailable(cluster / "peer1", "127.0.0.1", "witness", peerPort); }
                catch (const std::exception &) { wrongIdentityRejected = true; }
                validVersion = false;
                invalidVersionRejected = !quorumMemberAvailable(cluster / "peer1", "127.0.0.1", "peer2", peerPort);
            } catch (...) { quorumPeer.stop(); versionThread.join(); throw; }
            quorumPeer.stop(); versionThread.join();
            check(available);
            check(wrongIdentityRejected);
            check(invalidVersionRejected);
            rejected([&] { quorumMemberAvailable(cluster / "peer1", "127.0.0.1", "peer2", peerPort); });
        }
        // Reissue only the test peer's certificate for its second loopback address.
        checkedCommand({"openssl", "req", "-new", "-key", "member.key", "-subj", "/CN=peer2", "-out", "member.csr"}, secondBundle);
        writeAtomic(secondBundle / "extensions", "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth,clientAuth\nsubjectAltName=IP:127.0.0.2\n");
        checkedCommand({"openssl", "x509", "-req", "-in", "member.csr", "-CA", "../ca.crt", "-CAkey", "../ca.key", "-CAcreateserial",
            "-out", "member.crt", "-days", "1", "-sha256", "-extfile", "extensions"}, secondBundle);
        for (const auto member : {"peer1", "peer2"}) {
            auto configuration = readJson(cluster / member / "etcd.json");
            configuration["initial-cluster"] = "peer1=https://127.0.0.1:2380,peer2=https://127.0.0.2:2380,witness=https://127.0.0.3:2380";
            writeJson(cluster / member / "etcd.json", configuration);
        }
        applicationA = std::make_unique<LocalApplication>();
        applicationB = std::make_unique<LocalApplication>();
        applicationA->set("Plant overview.screen", "{\"name\":\"Plant A\"}");
        const auto socket = temporary / "setup.sock";
        control.set_address_family(AF_UNIX);
        control.Post("/accounts-action", [](const auto &, auto &response) { jsonReply(response, {{"ok", true}, {"users", 3}}); });
        if (!control.bind_to_port(socket.string(), 1)) throw std::runtime_error("Cannot bind control fixture");
        controlThread = std::thread([&] { control.listen_after_bind(); }); control.wait_until_ready();
        writeAtomic(temporary / "accounts-token", "test-capability");
        std::mutex recordsMutex;
        Json extraRecords = Json::object();
        std::int64_t planRevision = 20, activeRevision = 7;
        std::string activeOwner = "peer1";
        const auto records = [&] {
            if (!quorum) throw std::runtime_error("Quorum unavailable");
            std::lock_guard<std::mutex> lock(recordsMutex);
            auto result = extraRecords;
            result[activeRoleKey] = {{"value", base64Encode(activeOwner)}, {"mod_revision", activeRevision}, {"lease", 11}};
            return result;
        };
        const Transaction transaction = [&](const auto &compares, const auto &writes) {
            if (!quorum) return false;
            std::lock_guard<std::mutex> lock(recordsMutex);
            for (const auto &compare : compares) {
                const auto firstQuote = compare.find('"'), secondQuote = compare.find('"', firstQuote + 1);
                const auto key = compare.substr(firstQuote + 1, secondQuote - firstQuote - 1);
                const bool exists = key == activeRoleKey || extraRecords.contains(key);
                const auto currentRevision = compare.rfind("version", 0) == 0 ? (exists ? 1 : 0) : key == activeRoleKey ? activeRevision : exists ? recordRevision(extraRecords.at(key)) : 0;
                if (compare.find("= \"" + std::to_string(currentRevision) + "\"") == std::string::npos) return false;
            }
            for (const auto &write : writes) {
                std::istringstream input(write); std::string action, key, payload, leaseFlag; input >> action >> key;
                if (action == "del") { extraRecords.erase(key); continue; }
                input >> payload >> leaseFlag;
                extraRecords[key] = {{"value", base64Encode(payload)}, {"mod_revision", ++planRevision}};
                if (leaseFlag.rfind("--lease=", 0) == 0) extraRecords[key]["lease"] = std::stoll(leaseFlag.substr(8), nullptr, 16);
            }
            return true;
        };
        const NativeEtcd::Request leaseRequest = [](const auto &arguments, const auto &) {
            if (arguments.size() >= 2 && arguments[0] == "lease" && arguments[1] == "grant") return Json{{"ID", 777}};
            return Json::object();
        };
        writeJson(cluster / "peer2/screen-sync-revisions.json", {{"Legacy removed.screen", sha256("old")}});
        first = std::make_unique<PeerService>(cluster / "peer1", socket, applicationA->port, applicationA->port, records, transaction, leaseRequest);
        second = std::make_unique<PeerService>(cluster / "peer2", socket, applicationB->port, applicationB->port, records, transaction, leaseRequest);
        first->setRoleStatusPath(temporary / "role1.json"); second->setRoleStatusPath(temporary / "role2.json");
        first->bind(0, 0); second->bind(0, 0);
        first->setPeerPort(second->port()); second->setPeerPort(first->port());
        firstThread = std::thread([&] { first->listen(); }); secondThread = std::thread([&] { second->listen(); });
        const auto call = [&](const std::string &method, const std::string &path, const Json &body = Json(nullptr), const httplib::Headers &headers = httplib::Headers{}) {
            return authenticatedPeerRequest(cluster / "peer1", "127.0.0.2", method, path, body, headers, 10, second->port());
        };
        check(call("GET", "/workspace-catalog").body.at("complete") == true);
        check(call("POST", "/accounts-action", {{"action", "summary"}}).body.at("users") == 3);
        httplib::SSLClient noCertificate("127.0.0.2", second->port()); noCertificate.set_ca_cert_path((cluster / "ca.crt").string());
        rejected([&] { httpRequest(noCertificate, "GET", "/workspace-catalog"); });
        httplib::SSLClient witness("127.0.0.2", second->port(), (cluster / "witness/member.crt").string(), (cluster / "witness/member.key").string());
        witness.set_ca_cert_path((cluster / "ca.crt").string());
        check(httpRequest(witness, "POST", "/accounts-action", {{"action", "summary"}}).status == 403);
        const Json proposal{{"cluster_identity", sha256(readText(cluster / "ca.crt"))}, {"target_peer", "peer2"}};
        check(call("POST", "/workspace-prepare", proposal).status == 403);
        check(call("POST", "/workspace-prepare", proposal, {{"Cookie", "OPCBRIDGE_ADMIN_TOKEN=r1-" + std::string(64, 'b')}}).body.at("candidate_revision") == std::string(64, 'c'));
        check(call("GET", "/api/screens").status == 409); // Standby must never serve itself as the source.
        eventually([&] { return applicationB->get("Plant overview.screen") == applicationA->get("Plant overview.screen"); });
        eventually([&] { return loopbackRequest(second->statusPort(), "GET", "/summary").body.at("screen_sync_state") == "synced"; });
        check(applicationA->writes == 0 && applicationB->writes == 1);
        applicationB->set("Plant overview.screen", "standby edit");
        applicationA->set("Plant overview.screen", "primary edit");
        eventually([&] { return loopbackRequest(second->statusPort(), "GET", "/summary").body.at("screen_sync_state") == "conflict"; });
        check(applicationB->get("Plant overview.screen") == "standby edit" && applicationB->writes == 1);
        const auto sharedCookie = httplib::Headers{{"Cookie", "OPCBRIDGE_ADMIN_TOKEN=r1-" + std::string(64, 'b')}};
        const auto mergeCall = [&](const std::string &method, const std::string &path, const Json &body = nullptr) {
            httplib::Client client("127.0.0.1", first->statusPort());
            return httpRequest(client, method, path, body, sharedCookie, 40);
        };
        check(loopbackRequest(first->statusPort(), "GET", "/hmi-merge-preview").status == 403);
        applicationA->set("Only first.screen", "first screen");
        applicationB->set("Only second.screen", "second screen");
        { std::lock_guard<std::mutex> lock(applicationB->mutex); applicationB->images["pump.svg"] = "<svg>pump</svg>"; }
        const auto preview = requireSuccess(mergeCall("GET", "/hmi-merge-preview"));
        check(preview.at("catalogs").at("peer2").at("files").contains("images/pump.svg"));
        Json choices{{"screens/Plant overview.screen", "peer2"}, {"screens/Only first.screen", "peer1"}, {"screens/Only second.screen", "peer2"}, {"images/pump.svg", "peer2"}};
        Json expected{{"peer1", preview.at("catalogs").at("peer1").at("revision")}, {"peer2", preview.at("catalogs").at("peer2").at("revision")}};
        const auto operation = "12345678-1234-1234-1234-123456789abc";
        Json proposalMerge{{"id", operation}, {"choices", choices}, {"startup", "Only second"}, {"expected", expected}};
        auto stale = proposalMerge; stale["expected"]["peer1"] = std::string(64, '0');
        check(mergeCall("POST", "/hmi-merge-apply", stale).status == 409);
        applicationA->failMergeSeal = true;
        check(mergeCall("POST", "/hmi-merge-apply", proposalMerge).status == 400);
        check(requireSuccess(mergeCall("GET", "/hmi-merge-preview")).at("plan").at("phase") == "preparing");
        check(requireSuccess(mergeCall("POST", "/hmi-merge-apply", {{"cancel", true}})).at("phase") == "cancelled");
        check(applicationA->get("Plant overview.screen") == "primary edit" && applicationB->get("Plant overview.screen") == "standby edit");
        proposalMerge["id"] = "22345678-1234-1234-1234-123456789abc";
        applicationA->failMergeInstall = true;
        const auto interruptedMerge = mergeCall("POST", "/hmi-merge-apply", proposalMerge);
        check(interruptedMerge.status == 400 && interruptedMerge.body.at("error") == "Simulated interrupted install");
        check(requireSuccess(mergeCall("GET", "/hmi-merge-preview")).at("plan").at("phase") == "committed");
        check(mergeCall("POST", "/hmi-merge-apply", {{"cancel", true}}).status == 409);
        check(requireSuccess(mergeCall("POST", "/hmi-merge-apply", {{"resume", true}})).at("phase") == "applied");
        check(applicationA->get("Only first.screen") == "first screen" && applicationB->get("Only first.screen") == "first screen");
        check(applicationA->get("Only second.screen") == "second screen" && applicationB->get("Only second.screen") == "second screen");
        check(applicationA->get("Plant overview.screen") == "standby edit" && applicationB->get("Plant overview.screen") == "standby edit");
        check(applicationA->startup == "Only second" && applicationB->startup == "Only second");
        check(applicationA->images.at("pump.svg") == "<svg>pump</svg>" && applicationB->images.at("pump.svg") == "<svg>pump</svg>");
        const auto setImage = [](LocalApplication &app, const std::string &path, const std::string &raw) { std::lock_guard<std::mutex> lock(app.mutex); app.images[path] = raw; };
        const auto getImage = [](LocalApplication &app, const std::string &path) { std::lock_guard<std::mutex> lock(app.mutex); return app.images.count(path) ? app.images.at(path) : std::string{}; };
        const auto eraseImage = [](LocalApplication &app, const std::string &path) { std::lock_guard<std::mutex> lock(app.mutex); app.images.erase(path); };
        setImage(*applicationA, "pump.svg", "<svg>updated</svg>");
        eventually([&] { return getImage(*applicationB, "pump.svg") == "<svg>updated</svg>"; }, "image update");
        setImage(*applicationA, "added.png", "added image");
        eventually([&] { return getImage(*applicationB, "added.png") == "added image"; });
        eraseImage(*applicationA, "added.png");
        eventually([&] { return getImage(*applicationB, "added.png").empty(); }, "image deletion");
        { std::lock_guard<std::mutex> lock(applicationB->mutex); check(applicationB->syncBase.at("files").at("images/added.png").is_null()); }
        { std::lock_guard<std::mutex> lock(applicationA->mutex); applicationA->startup = "Only first"; }
        eventually([&] { std::lock_guard<std::mutex> lock(applicationB->mutex); return applicationB->startup == "Only first"; });
        setImage(*applicationB, "pump.svg", "standby edit"); setImage(*applicationA, "pump.svg", "active edit");
        eventually([&] { return loopbackRequest(second->statusPort(), "GET", "/summary").body.at("screen_sync_state") == "conflict"; });
        check(getImage(*applicationB, "pump.svg") == "standby edit");
        eraseImage(*applicationA, "pump.svg");
        check(getImage(*applicationB, "pump.svg") == "standby edit");
        eraseImage(*applicationB, "pump.svg");
        eventually([&] { return loopbackRequest(second->statusPort(), "GET", "/summary").body.at("screen_sync_state") == "synced"; });
        const auto authority = [&](PeerService &service, const std::string &owner, int revision, bool allowActive, const std::string &token = "test-capability") {
            httplib::Client client("127.0.0.1", service.statusPort());
            return httpRequest(client, "POST", "/hmi-sync-authority", {{"active_node", owner}, {"revision", revision}, {"allow_active", allowActive}}, {{"X-OPCBridge-Redundancy-Token", token}}, 5);
        };
        check(authority(*first, "peer1", 7, false).status == 409);
        check(authority(*second, "peer1", 7, false).status == 200);
        check(authority(*first, "peer1", 7, true).status == 200);
        check(authority(*second, "peer1", 6, false).status == 409);
        check(authority(*second, "peer1", 7, false, "wrong").status == 403);
        const auto roleStatus = [&](const std::string &member, const std::string &owner) {
            writeJson(temporary / (member == "peer1" ? "role1.json" : "role2.json"), {{"member", member}, {"active_node", owner},
                {"quorum_ok", true}, {"switchover_protocol", 1}, {"detail", member == owner ? "Active" : "Standby"}, {"updated_ms", wallTimeMillis()}});
        };
        roleStatus("peer1", "peer1"); roleStatus("peer2", "peer1");
        check(loopbackRequest(first->statusPort(), "POST", "/switchover-request", Json::object()).status == 403);
        auto oldController = readJson(temporary / "role2.json"); oldController.erase("switchover_protocol");
        writeJson(temporary / "role2.json", oldController);
        const auto outdated = mergeCall("POST", "/switchover-request", Json::object());
        check(outdated.status == 409 && outdated.body.at("error").get<std::string>().find("role controller update") != std::string::npos);
        roleStatus("peer2", "peer1");
        applicationA->operatorOnly = true;
        applicationA->allowWrites = false;
        check(mergeCall("POST", "/switchover-request", Json::object()).status == 403);
        applicationA->allowWrites = true;
        applicationB->set("Unsynced.screen", "must reject");
        const auto denied = mergeCall("POST", "/switchover-request", Json::object());
        check(denied.status == 409 && denied.body.at("error").get<std::string>().find("HMI") != std::string::npos);
        check(loopbackRequest(first->statusPort(), "GET", "/summary").body.at("switchover").at("phase") == "rejected");
        { std::lock_guard<std::mutex> lock(applicationB->mutex); applicationB->screens.erase("Unsynced.screen"); }
        const auto accepted = mergeCall("POST", "/switchover-request", Json::object());
        check(accepted.status == 202 && accepted.body.at("ok") == true);
        check(mergeCall("POST", "/switchover-request", Json::object()).status == 409);
        check(loopbackRequest(first->statusPort(), "GET", "/summary").body.at("switchover").at("id") == accepted.body.at("request_id"));
        std::string handoffRequest;
        { std::lock_guard<std::mutex> lock(recordsMutex); handoffRequest = base64Decode(extraRecords.at(handoffKey).at("value")); }
        check(loopbackRequest(second->statusPort(), "GET", "/switchover-proof?request=" + urlEncode(handoffRequest)).body.at("ready") == true);
        applicationA->set("Changed after request.screen", "new content");
        check(loopbackRequest(second->statusPort(), "GET", "/switchover-proof?request=" + urlEncode(handoffRequest)).body.at("ready") == false);
        { std::lock_guard<std::mutex> lock(applicationA->mutex); applicationA->screens.erase("Changed after request.screen"); }
        { std::lock_guard<std::mutex> lock(recordsMutex); activeOwner = "peer2"; activeRevision = 77; extraRecords.erase(handoffKey); extraRecords.erase(handoffAckKey); }
        roleStatus("peer1", "peer2"); roleStatus("peer2", "peer2");
        eventually([&] {
            const auto result = loopbackRequest(second->statusPort(), "GET", "/summary").body.at("switchover");
            return result.is_object() && result.value("phase", "") == "completed";
        });
        check(loopbackRequest(second->statusPort(), "GET", "/summary").body.at("switchover").at("id") == accepted.body.at("request_id"));
        setImage(*applicationB, "after-failover.svg", "new active image");
        eventually([&] { return getImage(*applicationA, "after-failover.svg") == "new active image"; });
        check(getImage(*applicationA, "added.png").empty() && getImage(*applicationB, "added.png").empty());
        { std::lock_guard<std::mutex> lock(applicationB->mutex); applicationB->startup = "Only second"; }
        eventually([&] { std::lock_guard<std::mutex> lock(applicationA->mutex); return applicationA->startup == "Only second"; });
        quorum = false;
        check(authority(*first, "peer2", 77, false).status == 409);
        applicationB->set("New screen.screen", "must not synchronize without quorum");
        eventually([&] { return loopbackRequest(second->statusPort(), "GET", "/summary").body.at("quorum_ok") == false; });
        check(applicationA->get("New screen.screen").empty());
        check(!fs::exists(cluster / "peer2/screen-sync-revisions.json"));
        { std::lock_guard<std::mutex> lock(applicationB->mutex); check(applicationB->syncBase.at("files").contains("screens/Plant overview.screen")); }
        finish();
        std::cout << checks << " native peer service checks passed\n";
    } catch (const std::exception &error) { finish(); std::cerr << error.what() << '\n'; return 1; }
}
