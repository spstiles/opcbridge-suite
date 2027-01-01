#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "peer_service.h"
#include <csignal>
#include <grp.h>
#include <iostream>

namespace {
volatile std::sig_atomic_t stopRequested = 0;
using namespace opcbridge::redundancy;

int integerOption(const std::map<std::string, std::string> &options, const std::string &name, int fallback)
{
    const auto found = options.find(name);
    if (found == options.end()) return fallback;
    if (found->second.empty() || found->second.size() > 5 || found->second.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument("Invalid port option.");
    const auto value = std::stoi(found->second);
    if (value < 1 || value > 65535) throw std::invalid_argument("Invalid port option.");
    return value;
}
std::string option(const std::map<std::string, std::string> &options, const std::string &name, const std::string &fallback)
{ const auto found = options.find(name); return found == options.end() ? fallback : found->second; }

template<class Service> void serve(Service &service)
{
    std::atomic<bool> finished{false};
    std::thread monitor([&] {
        while (!finished && !stopRequested) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (stopRequested) service.stop();
    });
    try { service.listen(); finished = true; monitor.join(); }
    catch (...) { finished = true; service.stop(); monitor.join(); throw; }
}
}

int main(int argc, char **argv)
{
    using namespace opcbridge::redundancy;
    try {
        if (argc == 2 && std::string(argv[1]) == "--version") {
            std::cout << "OPCBridge redundancy services (native C++)\n"; return 0;
        }
        if (argc < 2 || std::string(argv[1]) == "--help") {
            std::cout << "Usage: opcbridge-redundancy-services enrollment --instance peer|witness [--root PATH] [--runtime PATH] [--group NAME]\n"
                         "       opcbridge-redundancy-services peer [--directory PATH] [--control-socket PATH] [--hmi-port PORT] [--flow-port PORT]\n";
            return argc < 2 ? 2 : 0;
        }
        const std::string mode = argv[1];
        const std::set<std::string> allowed = mode == "enrollment"
            ? std::set<std::string>{"--instance", "--root", "--runtime", "--group", "--listen", "--port", "--system-units"}
            : mode == "peer" ? std::set<std::string>{"--directory", "--control-socket", "--hmi-port", "--flow-port", "--sync-port", "--status-port"}
            : std::set<std::string>{};
        if (allowed.empty()) throw std::invalid_argument("Unknown native redundancy service mode.");
        std::map<std::string, std::string> options;
        for (int i = 2; i < argc; i += 2) {
            if (i + 1 >= argc || !allowed.count(argv[i]) || !options.emplace(argv[i], argv[i + 1]).second)
                throw std::invalid_argument("Invalid or duplicate native service option.");
        }
        if (geteuid() != 0) throw std::runtime_error("Installed redundancy services require the service's root identity.");
        umask(0077);
        if (setenv("ETCDCTL_API", "3", 1)) throw std::runtime_error("Could not configure the quorum client.");
        std::signal(SIGTERM, [](int) { stopRequested = 1; });
        std::signal(SIGINT, [](int) { stopRequested = 1; });
        if (mode == "enrollment") {
            const auto instance = option(options, "--instance", "");
            const auto groupName = option(options, "--group", instance == "witness" ? "opcbridge-quorum" : "opcbridge");
            const auto group = getgrnam(groupName.c_str());
            if (!group) throw std::runtime_error("The configured redundancy service group is unavailable.");
            const gid_t runtimeGroup = group->gr_gid;
            const auto quorumGroupEntry = getgrnam("opcbridge-quorum");
            if (!quorumGroupEntry) throw std::runtime_error("The quorum service group is unavailable.");
            const gid_t quorumGroup = quorumGroupEntry->gr_gid;
            const fs::path root = option(options, "--root", "/etc/opcbridge-quorum");
            const fs::path runtime = option(options, "--runtime", "/run/opcbridge-enrollment");
            EnrollmentService service(root, instance, runtimeGroup, {}, quorumGroup);
            SetupCoordinator coordinator(root, runtime, option(options, "--system-units", "/etc/systemd/system"), service);
            service.setSetupHandler([&](const auto &path, const auto &body) { return coordinator.dispatch(path, body); });
            ReplacementWitness witness(root);
            service.setMaintenanceHandler([&] { if (instance == "witness") witness.tick(); else coordinator.maintenance(); });
            service.bind(runtime, option(options, "--listen", "0.0.0.0"), integerOption(options, "--port", 2383));
            serve(service);
        } else {
            PeerService service(option(options, "--directory", "/etc/opcbridge-quorum/peer"),
                option(options, "--control-socket", "/run/opcbridge-enrollment/control.sock"), integerOption(options, "--hmi-port", 3000));
            service.setFlowPort(integerOption(options, "--flow-port", 8098));
            service.bind(integerOption(options, "--sync-port", 2381), integerOption(options, "--status-port", 2382));
            serve(service);
        }
        return 0;
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
