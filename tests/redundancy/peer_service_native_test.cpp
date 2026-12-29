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
    int port = 0;
    LocalApplication()
    {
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
            jsonReply(response, {{"ok", true}, {"user_logged_in", valid}, {"user", {{"permissions", valid ? Json::array({"opcbridge.edit_config"}) : Json::array()}}}});
        });
        server.Post("/redundancy/workspace-prepare", [&](const auto &request, auto &response) {
            if (request.get_header_value("Cookie") != "OPCBRIDGE_ADMIN_TOKEN=r1-" + std::string(64, 'b')) { jsonReply(response, {{"ok", false}}, 403); return; }
            jsonReply(response, {{"ok", true}, {"candidate_revision", std::string(64, 'c')}});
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

void eventually(const std::function<bool()> &condition)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    while (!condition()) {
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("Timed out waiting for native synchronization");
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
        const auto records = [&] {
            if (!quorum) throw std::runtime_error("Quorum unavailable");
            return Json{{activeRoleKey, {{"value", base64Encode("peer1")}, {"mod_revision", "7"}}}};
        };
        first = std::make_unique<PeerService>(cluster / "peer1", socket, applicationA->port, applicationA->port, records);
        second = std::make_unique<PeerService>(cluster / "peer2", socket, applicationB->port, applicationB->port, records);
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
        quorum = false;
        applicationA->set("New screen.screen", "must not synchronize without quorum");
        eventually([&] { return loopbackRequest(second->statusPort(), "GET", "/summary").body.at("quorum_ok") == false; });
        check(applicationB->get("New screen.screen").empty());
        check(readJson(cluster / "peer2/screen-sync-revisions.json").contains("Plant overview.screen"));
        finish();
        std::cout << checks << " native peer service checks passed\n";
    } catch (const std::exception &error) { finish(); std::cerr << error.what() << '\n'; return 1; }
}
