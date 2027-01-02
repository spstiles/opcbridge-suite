#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "../../redundancy/peer_service.h"
#include <iostream>
#include <future>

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
    Json replacementWorkspaceFiles = Json::object();
    bool replacementWorkspaceReady = false, replacementWorkspaceLoading = false;
    int replacementWorkspaceInstalls = 0;
    Json accountDirectory{{"timeoutMinutes", 0}, {"groups", Json::array()}, {"users", Json::array({{{"username", "current-operator"}, {"kdf", {{"hashB64", "current-password-hash"}}}}})}};
    std::string accountMode = "central";
    bool accountRecovered = false;
    int pausedAccountSyncs = 0;
    Json syncBase{{"files", Json::object()}, {"startup_known", false}, {"startup", ""}};
    std::atomic<bool> failMergeInstall{false}, failMergeSeal{false}, allowWrites{true}, operatorOnly{false};
    Json referenceWorkspace{{"connections", Json::array()}, {"tags", Json::array()}};
    Json configuredControl{{"flow", false}, {"automation", false}};
    Json controlConfiguration = emptyControlConfiguration();
    Json loadedControlConfiguration = emptyControlConfiguration();
    std::map<std::string, bool> controlPaused;
    std::map<std::string, std::string> controlOperation;
    int controlProofPort = 0;
    std::string controlWorkspaceDigest = std::string(64, 'a');
    std::atomic<bool> controlWorkspaceReady{true};
    std::atomic<bool> failControlFlowWrite{false}, failControlFlowResume{false};
    std::atomic<bool> holdControlPause{false}, controlPauseHeld{false};
    std::atomic<int> controlRuntimeWrites{0}, controlRuntimeReloads{0};
    std::atomic<bool> failControlRead{false};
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
            std::lock_guard<std::mutex> lock(mutex);
            auto result = referenceWorkspace; result["ok"] = true; result["complete"] = true; jsonReply(response, result);
        });
        server.Get("/redundancy/workspace-revision", [&](const auto &, auto &response) {
            std::lock_guard<std::mutex> lock(mutex);
            jsonReply(response, {{"digest", controlWorkspaceDigest}, {"ready_for_takeover", controlWorkspaceReady.load()}});
        });
        server.Post("/redundancy/replacement-workspace", [&](const auto &request, auto &response) {
            if (request.get_header_value("X-OPCBridge-Enrollment") != "test-capability") { jsonReply(response, {{"ok", false}}, 403); return; }
            const auto body = Json::parse(request.body); std::lock_guard<std::mutex> lock(mutex);
            if (body.at("action") == "export") { jsonReply(response, {{"ok", true}, {"revision", std::string(64, 'a')}, {"files", replacementWorkspaceFiles}}); return; }
            if (body.at("action") == "install") {
                replacementWorkspaceFiles = body.at("files"); replacementWorkspaceLoading = true; ++replacementWorkspaceInstalls;
            }
            jsonReply(response, {{"ok", true}, {"ready", replacementWorkspaceReady}, {"loading", replacementWorkspaceLoading}, {"revision", std::string(64, 'a')}});
        });
        server.Post("/api/redundancy/accounts-local", [&](const auto &request, auto &response) {
            if (request.get_header_value("X-OPCBridge-Enrollment") != "test-capability") { jsonReply(response, {{"ok", false}}, 403); return; }
            std::lock_guard<std::mutex> lock(mutex); ++pausedAccountSyncs; jsonReply(response, {{"ok", true}});
        });
        server.Post("/redundancy/replacement-accounts", [&](const auto &request, auto &response) {
            if (request.get_header_value("X-OPCBridge-Enrollment") != "test-capability") { jsonReply(response, {{"ok", false}}, 403); return; }
            const auto body = Json::parse(request.body); std::lock_guard<std::mutex> lock(mutex);
            if (body.at("action") == "promote") { accountMode = "local"; accountRecovered = true; }
            else if (body.at("action") == "install") { accountMode = "central"; accountDirectory = body.at("directory"); accountRecovered = true; }
            if (!accountRecovered) { jsonReply(response, {{"ok", false}, {"error", "not recovered"}}, 409); return; }
            Json result{{"ok", true}, {"digest", sha256(accountDirectory.dump())}, {"mode", accountMode}};
            if (body.at("action") == "snapshot") result["directory"] = accountDirectory;
            jsonReply(response, result);
        });
        server.Get("/auth/status", [&](const auto &request, auto &response) {
            const bool valid = request.get_header_value("Cookie") == "OPCBRIDGE_ADMIN_TOKEN=r1-" + std::string(64, 'b');
            auto permissions = valid && !operatorOnly ? Json::array({"opcbridge.edit_config", "hmi.edit_screens", "suite.manage_server"}) : Json::array();
            if (valid && allowWrites) permissions.push_back("opcbridge.write_tags");
            jsonReply(response, {{"ok", true}, {"user_logged_in", valid}, {"user", {{"username", "admin"}, {"permissions", permissions}}}});
        });
        server.Get("/redundancy/automation-config", [&](const auto &request, auto &response) {
            if (request.get_header_value("Cookie") != "OPCBRIDGE_ADMIN_TOKEN=r1-" + std::string(64, 'b')) { jsonReply(response, {{"ok", false}}, 403); return; }
            std::lock_guard<std::mutex> lock(mutex);
            jsonReply(response, {{"ok", true}, {"automation", controlConfiguration.at("automation")}, {"redundant", configuredControl.at("automation")}});
        });
        server.Get("/configuration", [&](const auto &, auto &response) {
            if (failControlRead) { jsonReply(response, {{"ok", false}, {"error", "Saved Flow configuration could not be read."}}, 500); return; }
            std::lock_guard<std::mutex> lock(mutex);
            jsonReply(response, {{"ok", true}, {"drafts", controlConfiguration.at("drafts")}, {"deployed", controlConfiguration.at("deployed")}, {"redundant", configuredControl.at("flow")}});
        });
        server.Post("/redundancy/control-runtime", [&](const auto &request, auto &response) {
            try {
                if (request.get_header_value("Cookie") != "OPCBRIDGE_ADMIN_TOKEN=r1-" + std::string(64, 'b')) { jsonReply(response, {{"ok", false}}, 403); return; }
                const auto proof = requireSuccess(loopbackRequest(controlProofPort, "POST", "/control-runtime-proof", Json::parse(request.body), {{"Cookie", request.get_header_value("Cookie")}}));
                const auto component = proof.at("component").template get<std::string>(), action = proof.at("action").template get<std::string>();
                const auto operation = proof.at("operation_id").template get<std::string>();
                if (component == "flow" && action == "pause" && holdControlPause.load()) {
                    controlPauseHeld = true;
                    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                    while (holdControlPause.load() && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                std::lock_guard<std::mutex> lock(mutex);
                if (action == "pause") { controlPaused[component] = true; controlOperation[component] = operation; }
                else if (action == "write" || action == "reload") {
                    if (!controlPaused[component] || controlOperation[component] != operation) throw std::runtime_error("Runtime was not paused");
                    if (action == "write" && component == "flow" && failControlFlowWrite.exchange(false)) throw std::runtime_error("Injected Flow write failure");
                    auto &destination = action == "write" ? controlConfiguration : loadedControlConfiguration;
                    if (component == "automation") destination["automation"] = proof.at("configuration");
                    else { destination["drafts"] = proof.at("configuration").at("drafts"); destination["deployed"] = proof.at("configuration").at("deployed"); }
                    if (action == "write") ++controlRuntimeWrites; else ++controlRuntimeReloads;
                } else if (action == "resume" || action == "cancel") {
                    if (action == "resume") configuredControl[component] = true;
                    if (component == "flow" && failControlFlowResume.exchange(false)) throw std::runtime_error("Injected Flow release failure");
                    if (controlPaused[component] && controlOperation[component] != operation) throw std::runtime_error("The runtime pause belongs to another operation");
                    controlPaused[component] = false;
                }
                Json loaded = component == "automation" ? loadedControlConfiguration.at("automation") : Json{{"drafts", loadedControlConfiguration.at("drafts")}, {"deployed", loadedControlConfiguration.at("deployed")}};
                jsonReply(response, {{"ok", true}, {"protocol", 1}, {"operation_id", operation}, {"fenced", controlPaused[component]}, {"redundant", configuredControl.at(component)}, {"loaded", loaded}});
            } catch (const std::exception &error) { jsonReply(response, {{"ok", false}, {"error", error.what()}}, 409); }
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
            if (action == "snapshot-lock") { auto result = mergeCatalog(); result["ok"] = true; jsonReply(response, result); return; }
            if (action == "snapshot-release") { jsonReply(response, {{"ok", true}}); return; }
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
        control.Post("/recovery-status", [](const auto &, auto &response) { jsonReply(response, {{"ok", true}, {"ready", true}}); });
        control.Post("/recovery-export", [](const auto &, auto &response) { jsonReply(response, {{"ok", true}, {"material", {{"test_only", true}}}}); });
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
        first->setScadaPort(applicationA->port); second->setScadaPort(applicationB->port);
        first->setFlowPort(applicationA->port); second->setFlowPort(applicationB->port);
        first->bind(0, 0); second->bind(0, 0);
        applicationA->controlProofPort = first->statusPort(); applicationB->controlProofPort = second->statusPort();
        first->setPeerPort(second->port()); second->setPeerPort(first->port());
        firstThread = std::thread([&] { first->listen(); }); secondThread = std::thread([&] { second->listen(); });
        const auto call = [&](const std::string &method, const std::string &path, const Json &body = Json(nullptr), const httplib::Headers &headers = httplib::Headers{}) {
            return authenticatedPeerRequest(cluster / "peer1", "127.0.0.2", method, path, body, headers, 10, second->port());
        };
        check(call("GET", "/workspace-catalog").body.at("complete") == true);
        check(call("POST", "/accounts-action", {{"action", "summary"}}).body.at("users") == 3);
        check(call("POST", "/recovery-fetch", Json::object()).body.at("material").at("test_only") == true);
        const auto identityProof = [&](const std::string &address, const std::string &token) {
            return loopbackRequest(first->statusPort(), "POST", "/identity-source-proof", {{"source_address", address}}, {{"X-OPCBridge-Enrollment", token}});
        };
        check(identityProof("127.0.0.2", "wrong").status == 403);
        check(identityProof("127.0.0.2", "test-capability").body.at("required") == true);
        check(identityProof("192.0.2.88", "test-capability").body.at("required") == false);
        { std::lock_guard<std::mutex> lock(recordsMutex); extraRecords[replacementKey] = {{"value", base64Encode(base64Encode(Json{{"phase", "committed"}, {"source_member", "peer1"}, {"failed_member", "peer2"}, {"failed_address", "127.0.0.2"}, {"replacement_address", "127.0.0.4"}}.dump()))}, {"mod_revision", 40}}; }
        check(identityProof("127.0.0.2", "test-capability").status == 409);
        check(call("GET", "/identity-source-claim").status == 409);
        { std::lock_guard<std::mutex> lock(recordsMutex); extraRecords.erase(replacementKey); }

        const auto identities = RecoveryAuthority::fingerprints(RecoveryAuthority::fromInitialCluster(cluster));
        writeJson(cluster / "peer-identities.json", identities);
        check(call("POST", "/recovery-fetch", Json::object()).status == 200);
        auto retired = identities; retired["peer1"] = std::string(64, '0');
        writeJson(cluster / "peer-identities.json", retired);
        check(call("POST", "/recovery-fetch", Json::object()).status == 403);
        retired = identities; retired["peer2"] = std::string(64, '0');
        writeJson(cluster / "peer-identities.json", retired);
        rejected([&] { call("GET", "/workspace-catalog"); });
        fs::remove(cluster / "peer-identities.json");
        check(call("POST", "/recovery-fetch", Json::object()).status == 200);


        httplib::SSLClient noCertificate("127.0.0.2", second->port()); noCertificate.set_ca_cert_path((cluster / "ca.crt").string());
        rejected([&] { httpRequest(noCertificate, "GET", "/workspace-catalog"); });
        httplib::SSLClient witness("127.0.0.2", second->port(), (cluster / "witness/member.crt").string(), (cluster / "witness/member.key").string());
        witness.set_ca_cert_path((cluster / "ca.crt").string());
        check(httpRequest(witness, "POST", "/accounts-action", {{"action", "summary"}}).status == 403);
        check(httpRequest(witness, "POST", "/recovery-fetch", Json::object()).status == 403);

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
        check(loopbackRequest(first->statusPort(), "GET", "/control-merge-preview").status == 403);
        check(loopbackRequest(second->statusPort(), "GET", "/control-merge-preview", nullptr, sharedCookie).status != 200);
        applicationA->operatorOnly = true;
        check(mergeCall("GET", "/control-merge-preview").status == 403);
        applicationA->operatorOnly = false;
        {
            std::lock_guard<std::mutex> lock(applicationA->mutex);
            applicationA->controlConfiguration["automation"]["scripts"] = Json::array({{{"id", "first-control"}, {"name", "First control"}, {"source", "setTag('PLC', 'Output', 1);"}}});
        }
        {
            std::lock_guard<std::mutex> lock(applicationB->mutex);
            applicationB->controlConfiguration["automation"]["blocks"] = Json::array({{{"id", "second-control"}, {"name", "Second control"}, {"setup_source", "var n=0;"}, {"loop_source", "n++;"}}});
        }
        for (auto application : {applicationA.get(), applicationB.get()}) {
            std::lock_guard<std::mutex> lock(application->mutex);
            application->referenceWorkspace = {{"connections", Json::array({{{"id", "PLC"}, {"name", "Test PLC"}, {"driver", "ab_eip"}}})},
                {"tags", Json::array({{{"connection_id", "PLC"}, {"name", "Output"}}})}};
        }
        applicationB->failControlRead = true;
        check(mergeCall("GET", "/control-merge-preview?component=automation").status == 200); // Local Flow availability is irrelevant.
        applicationB->failControlRead = false;
        const auto beforeSetup = requireSuccess(mergeCall("GET", "/control-merge-preview?component=flow")).at("catalogs");
        Json prematureEdit{{"component", "flow"}, {"action", "save_draft"}, {"definition", {{"id", "new"}, {"name", "Not set up"}, {"nodes", Json::array()}, {"edges", Json::array()}}},
            {"expected_revisions", {{"peer1", beforeSetup["peer1"]["revision"]}, {"peer2", beforeSetup["peer2"]["revision"]}}}};
        const auto premature = mergeCall("POST", "/control-merge-apply", {{"action", "edit"}, {"operation_id", "62345678-1234-1234-1234-123456789abc"}, {"change", prematureEdit}});
        check(premature.status != 200 && premature.body.at("error").get<std::string>().find("setup") != std::string::npos);
        const auto controlPreview = requireSuccess(mergeCall("GET", "/control-merge-preview"));
        check(controlPreview.at("apply_available") == true);
        check(controlPreview.at("catalogs").at("peer1").at("items").at("scripts").at(0).at("name") == "First control");
        check(controlPreview.at("catalogs").at("peer2").at("items").at("blocks").at(0).at("name") == "Second control");
        Json controlProposal{{"expected_revisions", {{"peer1", controlPreview.at("catalogs").at("peer1").at("revision")},
            {"peer2", controlPreview.at("catalogs").at("peer2").at("revision")}}}, {"automation_settings_peer", "peer1"},
            {"scripts", Json::array({{{"target_id", "first-control"}, {"source", {{"peer", "peer1"}, {"id", "first-control"}}}}})},
            {"blocks", Json::array({{{"target_id", "second-control"}, {"source", {{"peer", "peer2"}, {"id", "second-control"}}}}})}, {"flows", Json::array()}};
        const auto controlCandidate = requireSuccess(mergeCall("POST", "/control-merge-preview", controlProposal)).at("candidate");
        check(controlCandidate.at("configuration").at("automation").at("scripts").size() == 1);
        check(controlCandidate.at("configuration").at("automation").at("blocks").size() == 1);
        check(applicationA->controlConfiguration.at("automation").at("blocks").empty()); // Preview is read-only.
        applicationB->failControlRead = true;
        check(mergeCall("GET", "/control-merge-preview").status != 200);
        applicationB->failControlRead = false;
        {
            std::lock_guard<std::mutex> lock(applicationB->mutex);
            applicationB->controlConfiguration["automation"]["blocks"][0]["loop_source"] = "n+=2;";
        }
        check(mergeCall("POST", "/control-merge-preview", controlProposal).status != 200);
        quorum = false;
        check(mergeCall("GET", "/control-merge-preview").status != 200);
        quorum = true;
        const auto setupPreview = requireSuccess(mergeCall("GET", "/control-merge-preview"));
        controlProposal["expected_revisions"] = {{"peer1", setupPreview.at("catalogs").at("peer1").at("revision")}, {"peer2", setupPreview.at("catalogs").at("peer2").at("revision")}};
        const std::string controlId = "33345678-1234-1234-1234-123456789abc";
        check(loopbackRequest(first->statusPort(), "POST", "/control-merge-apply", {{"action", "begin"}, {"operation_id", controlId}, {"selection", controlProposal}}).status == 403);
        check(requireSuccess(mergeCall("POST", "/control-merge-apply", {{"action", "begin"}, {"operation_id", controlId}, {"selection", controlProposal}})).at("phase") == "preparing");
        const auto controlStep = [&] { return mergeCall("POST", "/control-merge-apply", {{"action", "step"}, {"operation_id", controlId}}); };
        check(requireSuccess(controlStep()).at("phase") == "prepared");
        check(applicationA->controlRuntimeWrites == 0 && applicationB->controlRuntimeWrites == 0);
        applicationB->controlWorkspaceReady = false;
        check(controlStep().status != 200);
        check(requireSuccess(mergeCall("GET", "/control-merge-apply")).at("plan").at("phase") == "prepared");
        applicationB->controlWorkspaceReady = true;
        applicationA->holdControlPause = true;
        auto runningControlStep = std::async(std::launch::async, controlStep);
        eventually([&] { return applicationA->controlPauseHeld.load(); });
        const auto concurrentStep = controlStep();
        applicationA->holdControlPause = false;
        check(concurrentStep.status == 409);
        check(requireSuccess(runningControlStep.get()).at("phase") == "committed");
        check(!requireSuccess(mergeCall("GET", "/control-merge-preview")).at("plan").is_null());
        { std::lock_guard<std::mutex> lock(applicationB->mutex); applicationB->controlWorkspaceDigest = std::string(64, 'b'); }
        check(controlStep().status != 200);
        check(applicationA->controlRuntimeWrites == 0 && applicationB->controlRuntimeWrites == 0);
        { std::lock_guard<std::mutex> lock(applicationB->mutex); applicationB->controlWorkspaceDigest = std::string(64, 'a'); }
        applicationB->failControlFlowWrite = true;
        check(controlStep().status != 200);
        check(requireSuccess(mergeCall("GET", "/control-merge-apply")).at("plan").at("phase") == "committed");
        check(applicationB->controlPaused["flow"] && applicationB->controlPaused["automation"]);
        check(mergeCall("POST", "/control-merge-apply", {{"action", "cancel"}, {"operation_id", controlId}}).status != 200);
        check(requireSuccess(controlStep()).at("phase") == "applied");
        const int reloadsAfterInstall = applicationA->controlRuntimeReloads + applicationB->controlRuntimeReloads;
        applicationA->failControlFlowResume = true;
        check(controlStep().status != 200);
        check(requireSuccess(controlStep()).at("phase") == "completed");
        check(applicationA->controlRuntimeReloads + applicationB->controlRuntimeReloads == reloadsAfterInstall); // Lost release must not reset setup state.
        check(applicationA->controlConfiguration == applicationB->controlConfiguration);
        check(applicationA->loadedControlConfiguration == applicationA->controlConfiguration && applicationB->loadedControlConfiguration == applicationB->controlConfiguration);
        check(!applicationA->controlPaused["flow"] && !applicationA->controlPaused["automation"] && !applicationB->controlPaused["flow"] && !applicationB->controlPaused["automation"]);
        {
            std::lock_guard<std::mutex> lock(applicationB->mutex);
            applicationB->controlConfiguration["automation"]["scripts"][0]["source"] = "setTag('PLC','Output',2);";
            applicationB->loadedControlConfiguration["automation"] = applicationB->controlConfiguration["automation"];
        }
        const auto emptyFlowCatalogs = requireSuccess(mergeCall("GET", "/control-merge-preview?component=flow")).at("catalogs");
        const auto emptyFlowOperation = "82345678-1234-1234-1234-123456789abc";
        const Json emptyFlowSelection{{"components", Json::array({"flow"})}, {"expected_revisions", {{"peer1", emptyFlowCatalogs["peer1"]["revision"]}, {"peer2", emptyFlowCatalogs["peer2"]["revision"]}}},
            {"automation_settings_peer", "peer1"}, {"scripts", Json::array()}, {"blocks", Json::array()}, {"flows", Json::array()}};
        check(requireSuccess(mergeCall("POST", "/control-merge-apply", {{"action", "begin"}, {"operation_id", emptyFlowOperation}, {"selection", emptyFlowSelection}})).at("plan").at("components") == Json::array({"flow"}));
        for (const auto *phase : {"prepared", "committed", "applied", "completed"})
            check(requireSuccess(mergeCall("POST", "/control-merge-apply", {{"action", "step"}, {"operation_id", emptyFlowOperation}})).at("phase") == phase);
        check(applicationA->controlConfiguration["automation"] != applicationB->controlConfiguration["automation"]);
        const auto editCatalogs = requireSuccess(mergeCall("GET", "/control-merge-preview?component=flow")).at("catalogs");
        Json flowEdit{{"expected_revisions", {{"peer1", editCatalogs["peer1"]["revision"]}, {"peer2", editCatalogs["peer2"]["revision"]}}},
            {"component", "flow"}, {"action", "save_draft"}, {"definition", {{"id", "editor-draft"}, {"name", "Saved editor draft"}, {"enabled", true}, {"mode", "active"}, {"nodes", Json::array({{{"id", "input"}, {"type", "opc_tag_input"}, {"config", {{"connection_id", "not-selected"}, {"tag_name", "not-selected"}}}}})}, {"edges", Json::array()}}}};
        const auto editPreview = requireSuccess(mergeCall("POST", "/control-merge-preview", {{"change", flowEdit}}));
        check(editPreview.at("candidate").at("configuration").at("drafts").size() == 1);
        check(editPreview.at("reference_report").at("complete") == true);
        check(applicationA->controlConfiguration.at("drafts").empty());
        const auto editOperation = "92345678-1234-1234-1234-123456789abc";
        check(requireSuccess(mergeCall("POST", "/control-merge-apply", {{"action", "edit"}, {"operation_id", editOperation}, {"change", flowEdit}})).at("phase") == "preparing");
        for (const auto *phase : {"prepared", "committed", "applied", "completed"})
            check(requireSuccess(mergeCall("POST", "/control-merge-apply", {{"action", "step"}, {"operation_id", editOperation}})).at("phase") == phase);
        check(applicationA->controlConfiguration.at("drafts").size() == 1 && applicationB->controlConfiguration.at("drafts").size() == 1);
        check(applicationA->controlConfiguration.at("deployed").empty());
        check(applicationB->controlConfiguration["automation"]["scripts"][0]["source"] == "setTag('PLC','Output',2);");
        check(applicationB->loadedControlConfiguration["automation"] == applicationB->controlConfiguration["automation"]);
        check(mergeCall("POST", "/control-merge-preview", {{"change", flowEdit}}).status != 200); // A stale editor cannot overwrite the accepted edit.
        const auto deploymentCatalogs = requireSuccess(mergeCall("GET", "/control-merge-preview?component=flow")).at("catalogs");
        const Json unfinishedDeploy{{"component", "flow"}, {"action", "deploy"}, {"id", "editor-draft"},
            {"expected_revisions", {{"peer1", deploymentCatalogs["peer1"]["revision"]}, {"peer2", deploymentCatalogs["peer2"]["revision"]}}}};
        check(requireSuccess(mergeCall("POST", "/control-merge-preview", {{"change", unfinishedDeploy}})).at("reference_report").at("complete") == false);
        check(mergeCall("POST", "/control-merge-apply", {{"action", "edit"}, {"operation_id", "52345678-1234-1234-1234-123456789abc"}, {"change", unfinishedDeploy}}).status != 200);
        check(applicationA->controlConfiguration.at("deployed").empty() && applicationB->controlConfiguration.at("deployed").empty());

        // One authenticated request owns all phases; progress reads do not advance it.
        auto runEdit=flowEdit;runEdit["action"]="save";
        runEdit["definition"]["nodes"]=Json::array();
        runEdit["expected_revisions"]={{"peer1",deploymentCatalogs["peer1"]["revision"]},{"peer2",deploymentCatalogs["peer2"]["revision"]}};
        applicationA->controlPauseHeld=false;applicationA->holdControlPause=true;
        const auto runOperation="a2345678-1234-1234-1234-123456789abc";
        auto runFuture=std::async(std::launch::async,[&]{return mergeCall("POST","/control-merge-apply",{{"action","run"},{"command","edit"},{"operation_id",runOperation},{"change",runEdit}});});
        eventually([&]{return applicationA->controlPauseHeld.load();});
        check(requireSuccess(mergeCall("GET","/control-merge-apply")).at("running")==true);
        applicationA->holdControlPause=false;
        check(requireSuccess(runFuture.get()).at("phase")=="completed");
        check(requireSuccess(mergeCall("GET","/control-merge-apply")).at("running")==false);
        check(applicationA->controlConfiguration.at("deployed").size()==1);
        check(applicationB->controlConfiguration.at("deployed")[0].at("mode")=="active");

        const auto disconnectedCatalogs=requireSuccess(mergeCall("GET","/control-merge-preview?component=flow")).at("catalogs");
        runEdit["definition"]["name"]="Save after disconnect";
        runEdit["expected_revisions"]={{"peer1",disconnectedCatalogs["peer1"]["revision"]},{"peer2",disconnectedCatalogs["peer2"]["revision"]}};
        applicationA->controlPauseHeld=false;applicationA->holdControlPause=true;
        const auto disconnectedId="b2345678-1234-1234-1234-123456789abc";
        auto disconnected=std::async(std::launch::async,[&]{
            try { loopbackRequest(first->statusPort(),"POST","/control-merge-apply",{{"action","run"},{"command","edit"},{"operation_id",disconnectedId},{"change",runEdit}},sharedCookie,1); return false; }
            catch (const std::exception &) { return true; }
        });
        eventually([&]{return applicationA->controlPauseHeld.load();});
        check(disconnected.get()); // Client timed out and closed its connection.
        check(requireSuccess(mergeCall("GET","/control-merge-apply")).at("running")==true);
        applicationA->holdControlPause=false;
        eventually([&]{return requireSuccess(mergeCall("GET","/control-merge-apply")).at("plan").at("phase")=="completed";});
        check(applicationB->controlConfiguration.at("deployed")[0].at("name")=="Save after disconnect");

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
        const auto sourceSnapshot = requireSuccess(loopbackRequest(first->statusPort(), "GET", "/replacement-source-snapshot"));
        check(sourceSnapshot.at("workspace") == std::string(64, 'a') && sourceSnapshot.at("hmi").get<std::string>().size() == 64);
        check(call("GET", "/replacement-source-snapshot").status != 200);
        { std::lock_guard<std::mutex> lock(recordsMutex); extraRecords[replacementKey] = {{"value", base64Encode(base64Encode(Json{{"phase", "prepared"}}.dump()))}, {"mod_revision", 40}}; }
        const auto blockedMerge = mergeCall("POST", "/hmi-merge-apply", proposalMerge);
        check(blockedMerge.status >= 400 && blockedMerge.body.at("error").get<std::string>().find("replacement") != std::string::npos);
        { std::lock_guard<std::mutex> lock(recordsMutex); extraRecords.erase(replacementKey); }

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
        { std::lock_guard<std::mutex> lock(recordsMutex); extraRecords[replacementKey] = {{"value", base64Encode(base64Encode(Json{{"phase", "prepared"}}.dump()))}, {"mod_revision", 40}}; }
        const auto replacing = mergeCall("POST", "/switchover-request", Json::object());
        check(replacing.status == 409 && replacing.body.at("error").get<std::string>().find("replacement") != std::string::npos);
        { std::lock_guard<std::mutex> lock(recordsMutex); extraRecords.erase(replacementKey); }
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
        // Replacement transfer uses the enrolled TLS identities, not a browser
        // session. Its target must retain the operation's persistent role hold.
        const auto replacementId = randomHex(16);
        Json replacementPlan{{"operation_id", replacementId}, {"phase", "restoring_hmi"}, {"source_member", "peer2"}, {"failed_member", "peer1"},
            {"cluster_identity", sha256(readText(cluster / "peer1/ca.crt"))}, {"authority_revision", 77}};
        const auto replacementRecord = [&] { std::lock_guard<std::mutex> lock(recordsMutex); extraRecords[replacementKey] = {{"value", base64Encode(base64Encode(replacementPlan.dump()))}, {"mod_revision", 90}}; };
        replacementRecord();
        const auto restoreCall = [&](const std::string &token) { return loopbackRequest(second->statusPort(), "POST", "/replacement-hmi-restore", {{"operation_id", replacementId}}, {{"X-OPCBridge-Enrollment", token}}); };
        const auto targetCall = [&](const Json &body) { return authenticatedPeerRequest(cluster / "peer2", "127.0.0.1", "POST", "/replacement-hmi-step", body, {}, 10, first->port()); };
        const Json catalogStep{{"operation_id", replacementId}, {"action", "catalog"}, {"payload", nullptr}};
        check(restoreCall("wrong").status == 403);
        check(targetCall(catalogStep).status != 200);
        fs::create_directories(cluster / "enrollment");
        writeJson(cluster / "enrollment/replacement-hold.json", {{"operation_id", randomHex(16)}});
        check(targetCall(catalogStep).status == 409);
        writeJson(cluster / "enrollment/replacement-hold.json", {{"operation_id", replacementId}});
        check(targetCall(catalogStep).status == 200);
        auto invalidStep = catalogStep; invalidStep["action"] = "sync-startup";
        check(targetCall(invalidStep).status == 400);
        invalidStep["action"] = "seal"; invalidStep["payload"] = {{"id", "00000000-0000-0000-0000-000000000000"}};
        check(targetCall(invalidStep).status == 400);
        replacementPlan["authority_revision"] = 76; replacementRecord();
        check(targetCall(catalogStep).status == 409 && restoreCall("test-capability").status == 409);
        replacementPlan["authority_revision"] = 77; replacementRecord();
        applicationB->set("Replacement only.screen", "saved source data");
        roleStatus("peer2", "peer2");
        Json restoration = Json::object();
        for (int step = 0; step < 40 && !restoration.value("ready", false); ++step) restoration = requireSuccess(restoreCall("test-capability"));
        check(restoration.value("ready", false));
        check(applicationA->get("Replacement only.screen") == "saved source data");
        { std::scoped_lock lock(applicationA->mutex, applicationB->mutex); check(applicationA->mergeCatalog() == applicationB->mergeCatalog()); }
        check(fs::exists(cluster / "enrollment/replacement-hold.json"));
        replacementPlan["phase"] = "workspace_restoration_required"; replacementRecord();
        check(targetCall(catalogStep).status == 409 && restoreCall("test-capability").status == 409);
        replacementPlan["phase"] = "restoring_workspace";
        replacementPlan["source_revisions"] = {{"workspace", std::string(64, 'a')}}; replacementRecord();
        const auto workspaceAuthority = [&](PeerService &service, const std::string &action, const std::string &token) {
            return loopbackRequest(service.statusPort(), "POST", "/replacement-workspace-authority", {{"operation_id", replacementId}, {"action", action}}, {{"X-OPCBridge-Enrollment", token}});
        };
        const auto workspaceRestore = [&](const std::string &token) { return loopbackRequest(second->statusPort(), "POST", "/replacement-workspace-restore", {{"operation_id", replacementId}}, {{"X-OPCBridge-Enrollment", token}}); };
        check(workspaceAuthority(*second, "export", "wrong").status == 403);
        check(workspaceRestore("wrong").status == 403);
        check(workspaceAuthority(*second, "export", "test-capability").body.at("source") == true);
        check(workspaceAuthority(*first, "status", "test-capability").body.at("source") == false);
        check(workspaceAuthority(*second, "install", "test-capability").status == 403);
        check(workspaceAuthority(*first, "export", "test-capability").status == 403);
        fs::remove(cluster / "enrollment/replacement-hold.json");
        check(workspaceRestore("test-capability").status != 200);
        writeJson(cluster / "enrollment/replacement-hold.json", {{"operation_id", replacementId}});
        replacementPlan["source_revisions"]["workspace"] = std::string(64, 'b'); replacementRecord();
        check(workspaceRestore("test-capability").status == 409);
        replacementPlan["source_revisions"]["workspace"] = std::string(64, 'a'); replacementRecord();
        { std::lock_guard<std::mutex> lock(applicationB->mutex); applicationB->replacementWorkspaceFiles = {{"connections/test.json", {{"id", "test"}}}, {"tags/test.json", {{"connection_id", "test"}, {"tags", Json::array()}}}}; }
        roleStatus("peer2", "peer2");
        check(requireSuccess(workspaceRestore("test-capability")).at("ready") == false);
        check(requireSuccess(workspaceRestore("test-capability")).at("loading") == true);
        { std::scoped_lock lock(applicationA->mutex, applicationB->mutex);
            check(applicationA->replacementWorkspaceInstalls == 1 && applicationA->replacementWorkspaceFiles == applicationB->replacementWorkspaceFiles);
            applicationA->replacementWorkspaceReady = true; applicationA->replacementWorkspaceLoading = false;
        }
        check(requireSuccess(workspaceRestore("test-capability")).at("ready") == true);
        check(fs::exists(cluster / "enrollment/replacement-hold.json"));
        replacementPlan["phase"] = "accounts_restoration_required"; replacementRecord();
        check(workspaceRestore("test-capability").status == 409);
        replacementPlan["phase"] = "restoring_accounts"; replacementPlan["source_hostname"] = "survivor"; replacementRecord();
        const auto accountAuthority = [&](PeerService &service, const std::string &action, const std::string &token = "test-capability") {
            return loopbackRequest(service.statusPort(), "POST", "/replacement-account-authority", {{"operation_id", replacementId}, {"action", action}}, {{"X-OPCBridge-Enrollment", token}});
        };
        const auto accountRestore = [&] { return loopbackRequest(second->statusPort(), "POST", "/replacement-accounts-restore", {{"operation_id", replacementId}, {"action", "status"}}, {{"X-OPCBridge-Enrollment", "test-capability"}}); };
        check(accountAuthority(*second, "promote", "wrong").status == 403);
        check(accountAuthority(*second, "promote").body.at("source") == true);
        check(accountAuthority(*first, "promote").status == 403);
        check(accountAuthority(*first, "snapshot").status == 403);
        check(accountAuthority(*second, "install").status == 403);
        check(accountAuthority(*first, "install").body.at("source") == false);
        fs::remove(cluster / "enrollment/replacement-hold.json"); check(accountAuthority(*first, "install").status != 200);
        writeJson(cluster / "enrollment/replacement-hold.json", {{"operation_id", replacementId}});
        { std::lock_guard<std::mutex> lock(applicationA->mutex); applicationA->accountDirectory["users"][0]["username"] = "unrelated-local-user"; }
        const auto accountCopied = requireSuccess(accountRestore()); check(accountCopied.at("ready") == true);
        { std::scoped_lock lock(applicationA->mutex, applicationB->mutex);
            check(applicationA->accountDirectory == applicationB->accountDirectory && applicationB->accountMode == "local" && applicationA->accountMode == "central");
            check(applicationA->pausedAccountSyncs == 1 && applicationB->pausedAccountSyncs == 1);
        }
        replacementPlan["restored_workspace_revision"] = std::string(64, 'a');
        { std::lock_guard<std::mutex> lock(applicationB->mutex); replacementPlan["restored_hmi_revision"] = applicationB->mergeCatalog().at("revision"); }
        replacementPlan["restored_accounts_digest"] = accountCopied.at("digest"); replacementPlan["phase"] = "verifying"; replacementRecord();
        const auto proofCall = [&] { return authenticatedPeerRequest(cluster / "peer2", "127.0.0.1", "POST", "/replacement-final-proof", {{"operation_id", replacementId}}, {}, 10, first->port()); };
        check(requireSuccess(proofCall()).at("ready") == true);
        { std::lock_guard<std::mutex> lock(applicationA->mutex); applicationA->accountDirectory["users"][0]["kdf"]["hashB64"] = "unexpected-password"; }
        check(requireSuccess(proofCall()).at("ready") == false);
        replacementPlan["phase"] = "restoring_accounts"; replacementRecord(); check(requireSuccess(accountRestore()).at("ready") == true);
        replacementPlan["phase"] = "completed"; replacementRecord();
        check(accountAuthority(*second, "promote").status == 403);
        const auto maintenanceInstall = [&](const Json &directory) { return authenticatedPeerRequest(cluster / "peer2", "127.0.0.1", "POST", "/replacement-account-step", {{"operation_id", replacementId}, {"action", "install"}, {"directory", directory}}, {}, 10, first->port()); };
        Json updatedDirectory;
        { std::lock_guard<std::mutex> lock(applicationB->mutex); updatedDirectory = applicationB->accountDirectory; }
        updatedDirectory["users"][0]["kdf"]["hashB64"] = "new-source-password";
        { std::lock_guard<std::mutex> lock(applicationB->mutex); applicationB->accountDirectory = updatedDirectory; }
        check(maintenanceInstall(updatedDirectory).status == 200);
        { std::lock_guard<std::mutex> lock(applicationA->mutex); check(applicationA->pausedAccountSyncs == 2 && applicationA->accountDirectory == updatedDirectory); }
        const auto refreshCache = [&](const std::string &token) { return loopbackRequest(first->statusPort(), "POST", "/replacement-account-refresh", Json::object(), {{"X-OPCBridge-Enrollment", token}}); };
        check(refreshCache("wrong").status == 403);
        check(requireSuccess(refreshCache("test-capability")).at("ready") == true);
        { std::lock_guard<std::mutex> lock(recordsMutex); extraRecords.erase(replacementKey); }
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
