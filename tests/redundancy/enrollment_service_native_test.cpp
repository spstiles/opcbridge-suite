#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "../../redundancy/enrollment_service.h"
#include <atomic>
#include <iostream>

using namespace opcbridge::redundancy;
static int checks = 0;
void check(bool condition) { ++checks; if (!condition) throw std::runtime_error("Enrollment service check failed: " + std::to_string(checks)); }
template<class Function> void rejected(Function function) { bool failed = false; try { function(); } catch (const std::exception &) { failed = true; } check(failed); }

int main()
{
    fs::path temporary;
    std::unique_ptr<EnrollmentService> peer, witness;
    std::thread peerThread, witnessThread;
    const auto finish = [&] {
        if (peer) peer->stop();
        if (witness) witness->stop();
        if (peerThread.joinable()) peerThread.join();
        if (witnessThread.joinable()) witnessThread.join();
        if (!temporary.empty()) fs::remove_all(temporary);
    };
    try {
        auto pattern = (fs::temp_directory_path() / "opcbridge-native-endpoint-XXXXXX").string();
        std::vector<char> buffer(pattern.begin(), pattern.end()); buffer.push_back('\0');
        if (!mkdtemp(buffer.data())) throw std::runtime_error("Could not create test directory");
        temporary = buffer.data();
        EnrollmentDependencies dependencies;
        std::atomic<int> starts{0};
        dependencies.startServices = [&](const auto &) { ++starts; };
        dependencies.quorum = [](const auto &) { return true; };
        peer = std::make_unique<EnrollmentService>(temporary / "peer-state", "peer", getgid(), dependencies);
        witness = std::make_unique<EnrollmentService>(temporary / "witness-state", "witness", getgid(), dependencies);
        peer->setSetupHandler([](const auto &, const auto &) { return Json{{"ok", true}, {"native", true}}; });
        peer->bind(temporary / "peer-run", "127.0.0.1", 0);
        witness->bind(temporary / "witness-run", "127.0.0.1", 0);
        peerThread = std::thread([&] { peer->listen(); });
        witnessThread = std::thread([&] { witness->listen(); });
        const auto local = unixRequest(peer->socket(), "GET", "/status");
        check(local.status == 200 && local.body.at("enrolled") == false);
        check(local.body.at("pairing_code") == peer->pairingCode());
        const auto peerCode = peer->pairingCode();
        check(bootstrapRequest("127.0.0.1", peerCode, "/identity", nullptr, peer->port()).at("instance") == "peer");
        rejected([&] { bootstrapRequest("127.0.0.1", std::nullopt, "/identity", nullptr, peer->port()); });
        rejected([&] { bootstrapRequest("127.0.0.1", std::string(64, '0') + peerCode.substr(64), "/identity", nullptr, peer->port()); });
        rejected([&] { bootstrapRequest("127.0.0.1", peerCode.substr(0, 65) + std::string(32, '0'), "/identity", nullptr, peer->port()); });
        check(bootstrapRequest("127.0.0.1", std::nullopt, "/identity", nullptr, witness->port()).at("instance") == "witness");
        check(unixRequest(peer->socket(), "POST", "/accounts-preview", Json::object()).body.at("native") == true);
        // Even a valid bootstrap token cannot invoke post-enrollment setup over the public listener.
        httplib::SSLClient external("127.0.0.1", peer->port()); external.enable_server_certificate_verification(false);
        const auto denied = httpRequest(external, "POST", "/accounts-preview", Json::object(), {{"Authorization", "Bearer " + peerCode.substr(65)}});
        check(denied.status == 400);
        initializeNativeCluster(temporary / "cluster", {"192.0.2.1", "192.0.2.2", "192.0.2.3"});
        const auto bundle = [&](const std::string &member) {
            Json files = Json::object();
            for (const auto &file : bundleFiles) files[file] = readText(temporary / "cluster" / member / file);
            return Json{{"member", member}, {"files", files}};
        };
        const auto witnessBundle = bundle("witness");
        check(bootstrapRequest("127.0.0.1", std::nullopt, "/enroll", witnessBundle, witness->port()).at("member") == "witness");
        check(bootstrapRequest("127.0.0.1", std::nullopt, "/enroll", witnessBundle, witness->port()).at("member") == "witness");
        auto replacement = witnessBundle;
        auto configuration = Json::parse(replacement["files"]["etcd.json"].get<std::string>());
        configuration["initial-cluster-token"] = "unrelated-cluster";
        replacement["files"]["etcd.json"] = configuration.dump();
        rejected([&] { bootstrapRequest("127.0.0.1", std::nullopt, "/enroll", replacement, witness->port()); });
        check(bootstrapRequest("127.0.0.1", peerCode, "/enroll", bundle("peer2"), peer->port()).at("member") == "peer2");
        const auto enrolled = unixRequest(peer->socket(), "GET", "/status").body;
        check(enrolled.at("enrolled") == true && enrolled.at("quorum") == true && enrolled.at("member") == "peer2");
        check(starts == 3);
        struct stat mode{};
        check(stat(peer->socket().c_str(), &mode) == 0 && (mode.st_mode & 0777) == 0660);
        check(stat((temporary / "peer-run/accounts-token").c_str(), &mode) == 0 && (mode.st_mode & 0777) == 0640);
        // Exercise initial coordination and retry without installing or starting system services.
        const auto coordinatorRoot = temporary / "coordinator";
        const auto otherRoot = temporary / "other";
        const auto witnessRoot = temporary / "fresh-witness";
        createPrivateDirectory(coordinatorRoot / "enrollment");
        createPrivateDirectory(otherRoot);
        createPrivateDirectory(witnessRoot);
        EnrollmentService otherServer(otherRoot, "peer", getgid(), dependencies);
        EnrollmentService freshWitness(witnessRoot, "witness", getgid(), dependencies);
        EnrollmentDependencies coordinatorDependencies = dependencies;
        coordinatorDependencies.interfaces = [] { return Json::array({{{"addr_info", Json::array({{{"local", "192.0.2.1"}}})}}}); };
        std::vector<std::string> requests;
        coordinatorDependencies.bootstrap = [&](const auto &address, const auto &, const auto &route, const auto &body) {
            requests.push_back(address + route);
            auto &destination = address == "192.0.2.2" ? otherServer : freshWitness;
            return route == "/identity" ? destination.identity() : destination.install(body);
        };
        EnrollmentService coordinator(coordinatorRoot, "peer", getgid(), coordinatorDependencies);
        Json selection{{"local_address", "192.0.2.1"}, {"other_address", "192.0.2.2"},
            {"witness_address", "192.0.2.3"}, {"shared_address", "192.0.2.50"},
            {"other_code", std::string(64, 'a') + "." + std::string(32, 'b')}};
        auto invalid = selection; invalid["witness_address"] = "192.0.2.50";
        rejected([&] { coordinator.enrollCluster(invalid); });
        check(requests.empty() && !fs::exists(coordinatorRoot / "enrollment/plan.json"));
        invalid = selection; invalid["other_code"] = "192.0.2.2";
        rejected([&] { coordinator.enrollCluster(invalid); });
        check(requests.empty());
        const auto coordinated = coordinator.enrollCluster(selection);
        check(coordinated.at("enrolled") == true && coordinated.at("quorum") == true);
        check(requests == std::vector<std::string>{"192.0.2.2/identity", "192.0.2.3/identity", "192.0.2.3/enroll", "192.0.2.2/enroll"});
        const auto firstKey = readText(coordinatorRoot / "peer/member.key");
        check(coordinator.enrollCluster(selection).at("enrolled") == true);
        check(readText(coordinatorRoot / "peer/member.key") == firstKey);
        invalid = selection; invalid["shared_address"] = "192.0.2.60";
        rejected([&] { coordinator.enrollCluster(invalid); });
        check(readJson(coordinatorRoot / "enrollment/plan.json").at("addresses")[3] == "192.0.2.50");
        finish();
        std::cout << checks << " native enrollment endpoint checks passed\n";
    } catch (const std::exception &error) { finish(); std::cerr << error.what() << '\n'; return 1; }
}
