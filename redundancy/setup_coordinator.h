#pragma once
#include "enrollment_service.h"
#include "replacement_coordinator.h"
#include "replacement_target.h"
#include "replacement_admission.h"
#include "witness_replacement.h"
#include <sys/file.h>

namespace opcbridge::redundancy {
inline std::int64_t wallTimeMillis()
{ return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

struct SetupDependencies {
    std::function<CommandResult(const std::vector<std::string> &)> systemCommand = [](const auto &arguments) { return command(arguments); };
    std::function<Json(const Json &)> localAccounts;
    std::function<Json(const std::string &, const Json &, int)> remote;
    std::function<bool()> guard;
    std::function<void()> wait = [] { std::this_thread::sleep_for(std::chrono::seconds(1)); };
    fs::path authorityLock = "/run/opcbridge-io-grant.lock";
};

class SetupCoordinator {
public:
    SetupCoordinator(fs::path root, fs::path runtime, fs::path systemUnits, EnrollmentService &enrollment, SetupDependencies dependencies = {})
        : root_(std::move(root)), runtime_(std::move(runtime)), units_(std::move(systemUnits)), enrollment_(enrollment), dependencies_(std::move(dependencies)) {}

    Json dispatch(const std::string &path, const Json &body)
    {
        if (path.rfind("/witness-replacement-", 0) == 0) {
            WitnessReplacementDependencies dependencies;
            dependencies.systemCommand = dependencies_.systemCommand;
            return WitnessReplacement(root_, enrollment_, dependencies).dispatch(path, body);
        }
        if (path == "/replacement-admission") {
            ReplacementAdmissionDependencies admission;
            admission.systemCommand = dependencies_.systemCommand; admission.wait = dependencies_.wait;
            return ReplacementAdmission(root_, runtime_, admission).step(body);
        }
        if (path == "/replacement-enroll") {
            ReplacementTargetDependencies targetDependencies;
            targetDependencies.systemCommand = dependencies_.systemCommand;
            if (dependencies_.guard) targetDependencies.guard = dependencies_.guard;
            targetDependencies.wait = dependencies_.wait;
            ReplacementTarget target(root_, units_, enrollment_, targetDependencies);
            return target.install(body);
        }
        if (path.rfind("/replacement-", 0) == 0) {
            ReplacementCoordinator replacement(root_, runtime_, enrollment_);
            return replacement.dispatch(path, body);
        }
        if (path == "/accounts-preview" || path == "/accounts-setup") return accounts(body, path == "/accounts-preview");
        if (path == "/accounts-action") return accountAction(body);
        if (path == "/activation-check") { auto result = activationPlan(body); result["ok"] = true; return result; }
        if (path == "/activation-guard") return prepareActivation(body);
        if (path == "/activation-start") return startActivation(body);
        if (path == "/activation") return activate(body);
        throw std::invalid_argument("Unsupported setup action.");
    }

    void maintenance()
    {
        if (fs::exists(root_ / "enrollment/witness-replacement-running.json")) {
            WitnessReplacementDependencies dependencies; dependencies.systemCommand = dependencies_.systemCommand;
            WitnessReplacement(root_, enrollment_, dependencies).maintenance();
        }
        if (!fs::exists(root_ / "enrollment/replacement-running.json")) return;
        ReplacementCoordinator replacement(root_, runtime_, enrollment_); replacement.maintenance();
    }

    std::string clusterIdentity() const
    {
        const auto config = readJson(root_ / "peer/etcd.json");
        // Preserve the Python-era canonical material so existing enrollment state remains valid.
        const std::string material = "{\"ca\": " + Json(readText(root_ / "peer/ca.crt")).dump() +
            ", \"members\": " + config.at("initial-cluster").dump() + ", \"token\": " + config.at("initial-cluster-token").dump() + "}";
        return sha256(material);
    }

    Json accountAction(const Json &body)
    {
        checkCluster(body);
        const auto config = readJson(root_ / "peer/etcd.json");
        const auto member = config.at("name").get<std::string>();
        const auto hosts = members(config);
        const auto action = body.at("action").get<std::string>();
        const auto source = body.value("source", std::string{});
        const std::set<std::string> actions{"summary", "source-check", "configure", "login", "verify", "logout", "complete", "invalidate"};
        if (!actions.count(action)) throw std::invalid_argument("Unsupported account setup action.");
        if (action != "summary" && source != "peer1" && source != "peer2")
            throw std::invalid_argument("Choose one of the enrolled servers as the account source.");
        if ((action == "source-check" || action == "login" || action == "logout") && source != member)
            throw std::invalid_argument("This action must run on the selected account source.");
        if (action == "configure" && source == member) throw std::invalid_argument("The account source cannot synchronize from itself.");
        if (action == "invalidate") { fs::remove(root_ / "enrollment/accounts.json"); syncDirectory(root_ / "enrollment"); return {{"ok", true}}; }
        if (action == "complete") {
            Json record{{"cluster_identity", clusterIdentity()}, {"source", source}, {"source_address", hosts.at(source)},
                {"shared_login_verified", body.value("shared_login_verified", false)}, {"updated_ms", wallTimeMillis()}};
            writeJson(root_ / "enrollment/accounts.json", record);
            record["ok"] = true; return record;
        }
        auto request = body;
        request["source_address"] = hosts.value(source, Json(nullptr));
        if (action == "login") {
            const auto shared = ipv4(body.at("shared_address").get<std::string>());
            for (const auto &address : hosts) if (address == shared) throw std::invalid_argument("The shared IP must differ from all members.");
            request["shared_address"] = shared;
        }
        if (dependencies_.localAccounts) return dependencies_.localAccounts(request);
        return requireSuccess(loopbackRequest(3010, "POST", "/api/redundancy/accounts-local", request,
            {{"X-OPCBridge-Enrollment", readText(runtime_ / "accounts-token")}}, 90));
    }

    Json accounts(const Json &body, bool preview)
    {
        const auto config = readJson(root_ / "peer/etcd.json");
        const auto member = config.at("name").get<std::string>();
        if (member != "peer1" && member != "peer2") throw std::invalid_argument("Account setup must run on an OPCBridge server.");
        const auto hosts = members(config);
        Json names = hosts;
        if (fs::exists(root_ / "enrollment/plan.json")) names = readJson(root_ / "enrollment/plan.json").at("hostnames");
        else if (fs::exists(root_ / "member-names.json")) names = readJson(root_ / "member-names.json");
        const auto perform = [&](const std::string &peer, const std::string &action, Json fields = Json::object()) {
            fields["cluster_identity"] = clusterIdentity(); fields["action"] = action;
            return peer == member ? accountAction(fields) : peerRequest("/accounts-action", fields, 110);
        };
        Json summaries = Json::object();
        for (const auto peer : {"peer1", "peer2"}) summaries[peer] = perform(peer, "summary");
        if (preview) {
            Json result{{"ok", true}, {"servers", summaries}};
            for (const auto peer : {"peer1", "peer2"}) result["servers"][peer]["hostname"] = names.at(peer);
            const auto cookie = body.value("cookie", std::string{});
            if (std::regex_match(cookie, std::regex("OPCBRIDGE_ADMIN_TOKEN=r1-[0-9a-f]{64}"))) {
                std::vector<std::string> sources;
                for (const auto peer : {"peer1", "peer2"}) if (summaries[peer].value("mode", std::string{}) == "local") sources.emplace_back(peer);
                if (sources.size() == 1) {
                    const auto source = sources.front(); const auto target = source == "peer1" ? "peer2" : "peer1";
                    auto central = summaries[target].value("central_url", std::string{});
                    if (const auto scheme = central.find("://"); scheme != std::string::npos) central = central.substr(scheme + 3);
                    central = central.substr(0, central.find_first_of(":/"));
                    if (summaries[target].value("mode", std::string{}) == "central" && hosts.at(source) == central) {
                        try {
                            for (const auto &peer : {source, std::string(target)}) perform(peer, "verify", {{"source", source}, {"cookie", cookie}});
                            for (const auto &peer : {std::string(target), source}) perform(peer, "complete", {{"source", source}, {"shared_login_verified", true}});
                            result["accounts"] = {{"source", source}, {"source_address", hosts.at(source)}, {"shared_login_verified", true}};
                        } catch (const std::invalid_argument &error) { result["verification_error"] = error.what(); }
                    }
                }
            }
            return result;
        }
        const auto source = body.at("source").get<std::string>();
        if (source != "peer1" && source != "peer2") throw std::invalid_argument("Choose one of the enrolled servers as the account source.");
        const std::string target = source == "peer1" ? "peer2" : "peer1";
        Json credentials{{"source", source}, {"username", body.at("username")}, {"password", body.at("password")}};
        perform(source, "source-check", credentials);
        for (const auto peer : {"peer1", "peer2"}) perform(peer, "invalidate", {{"source", source}});
        auto configuration = credentials; configuration["source_name"] = names.at(source);
        perform(target, "configure", configuration);
        const auto activation = activationState();
        const bool activated = !activation.is_null() && activation.value("phase", std::string{}) == "enabled";
        if (activated) {
            auto login = credentials; login["shared_address"] = activation.at("shared_address");
            const auto cookie = perform(source, "login", login).at("cookie").get<std::string>();
            try {
                for (const auto &peer : {source, target}) perform(peer, "verify", {{"source", source}, {"cookie", cookie}});
            } catch (...) {
                try { perform(source, "logout", {{"source", source}, {"cookie", cookie}}); } catch (...) {}
                throw;
            }
            perform(source, "logout", {{"source", source}, {"cookie", cookie}});
        }
        for (const auto &peer : {target, source}) perform(peer, "complete", {{"source", source}, {"shared_login_verified", activated}});
        return {{"ok", true}, {"source", source}, {"hostname", names.at(source)},
            {"users", summaries.at(source).at("users")}, {"shared_login_verified", activated}};
    }

    Json activationPlan(const Json &body) const
    {
        checkCluster(body);
        if (enrollment_.status().at("quorum") != true) throw std::invalid_argument("Confirm quorum before enabling redundancy.");
        const auto config = readJson(root_ / "peer/etcd.json");
        const auto hosts = members(config);
        const auto member = config.at("name").get<std::string>();
        const auto shared = ipv4(body.at("shared_address").get<std::string>());
        in_addr ip{}; inet_pton(AF_INET, shared.c_str(), &ip);
        const auto numeric = ntohl(ip.s_addr);
        if ((numeric >> 24) == 0 || (numeric >> 24) == 127 || (numeric >> 28) >= 14)
            throw std::invalid_argument("Choose an unused shared IP, distinct from all three members.");
        for (const auto &host : hosts) if (host == shared) throw std::invalid_argument("The shared IP must differ from all three members.");
        const auto interfaces = Json::parse(systemChecked({"ip", "-j", "-4", "address", "show"}));
        std::vector<std::pair<std::string, int>> matches;
        for (const auto &interface : interfaces) for (const auto &row : interface.value("addr_info", Json::array()))
            if (row.at("local") == hosts.at(member)) matches.emplace_back(interface.at("ifname"), row.at("prefixlen"));
        if (matches.size() != 1) throw std::invalid_argument("Could not identify this server's enrolled network interface.");
        const auto &[interface, prefix] = matches.front();
        if (!std::regex_match(interface, std::regex("[a-zA-Z0-9_.-]+")) || interface == "." || interface == ".." || interface == "lo" || prefix < 1 || prefix > 30)
            throw std::invalid_argument("Unsupported network interface.");
        in_addr local{}; inet_pton(AF_INET, hosts.at(member).get<std::string>().c_str(), &local);
        const auto mask = static_cast<std::uint32_t>(0xffffffffu << (32 - prefix));
        const auto network = ntohl(local.s_addr) & mask;
        if ((numeric & mask) != network || numeric == network || numeric == (network | ~mask))
            throw std::invalid_argument("The shared IP must be a usable address on the enrolled network.");
        const auto previous = activationState();
        if (!previous.is_null() && previous.at("shared_address") != shared)
            throw std::invalid_argument("Activation has already started with another shared IP. Finish that setup before changing it.");
        for (const auto unit : {"opcbridge.service", "opcbridge-redundancy-role.service", "opcbridge-redundancy-sessions.service", "opcbridge-lab-screen-sync.service"})
            systemChecked({"systemctl", "cat", unit});
        return {{"shared_address", shared}, {"interface", interface}, {"cluster_identity", clusterIdentity()}, {"member", member}};
    }

    Json prepareActivation(const Json &body)
    {
        auto plan = activationPlan(body);
        if (body.contains("hostnames")) {
            const auto &names = body.at("hostnames");
            if (!names.is_object() || names.size() != 3) throw std::invalid_argument("Invalid hostnames for the enrolled members.");
            for (const auto name : {"peer1", "peer2", "witness"}) {
                const auto text = names.at(name).get<std::string>();
                if (text.empty() || text.size() > 255 || std::any_of(text.begin(), text.end(), [](unsigned char value) { return value < 32; }))
                    throw std::invalid_argument("Invalid hostnames for the enrolled members.");
            }
            writeJson(root_ / "member-names.json", names, 0644);
        }
        if (!activationState().is_null() && guardReady()) { plan["ok"] = true; plan["guarded"] = true; return plan; }
        const auto probe = dependencies_.systemCommand({"arping", "-D", "-q", "-I", plan.at("interface"), "-c", "2", "-w", "3", plan.at("shared_address")});
        if (probe.status) throw std::invalid_argument("The shared IP answered an address probe. Choose an unused address.");
        auto state = plan; state["phase"] = "guarding"; writeJson(root_ / "enrollment/activation.json", state);
        systemChecked({"systemctl", "stop", "opcbridge-redundancy-role.service"});
        fs::create_directories(units_ / "opcbridge.service.d");
        writeAtomic(units_ / "opcbridge.service.d/30-redundancy-lab.conf", "[Service]\nEnvironment=OPCBRIDGE_REDUNDANCY_AUTHORITY_FILE=/run/opcbridge-io-grant\n");
        systemChecked({"systemctl", "daemon-reload"}); systemChecked({"systemctl", "restart", "opcbridge.service"});
        for (int attempt = 0; attempt < 15; ++attempt) {
            if (guardReady()) {
                state["phase"] = "guarded"; writeJson(root_ / "enrollment/activation.json", state);
                plan["ok"] = true; plan["guarded"] = true; return plan;
            }
            dependencies_.wait();
        }
        throw std::invalid_argument("The bridge restarted, but its I/O guard could not be confirmed. Retry Enable redundancy.");
    }

    Json startActivation(const Json &body)
    {
        if (fs::exists(root_ / "enrollment/replacement-hold.json")) throw std::invalid_argument("Finish replacement restoration before enabling this server's role.");
        auto plan = activationPlan(body);
        const auto previous = activationState();
        if (previous.is_null() || !guardReady()) throw std::invalid_argument("Both bridges must have their I/O guards prepared before roles start.");
        if (previous.at("phase") == "enabled") {
            systemChecked({"systemctl", "start", "opcbridge-redundancy-role.service"}); plan["ok"] = true; return plan;
        }
        systemChecked({"systemctl", "stop", "opcbridge-redundancy-role.service"});
        const int lock = open(dependencies_.authorityLock.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (lock < 0) throw std::runtime_error("Could not check the role authority lock.");
        const auto held = flock(lock, LOCK_EX | LOCK_NB); close(lock);
        if (held) throw std::invalid_argument("Another role process still holds the authority lock.");
        writeAtomic(root_ / "role.env", "OPCBRIDGE_MEMBER_DIR=" + Json((root_ / "peer").string()).dump() +
            "\nOPCBRIDGE_SHARED_IP=" + plan.at("shared_address").get<std::string>() +
            "\nOPCBRIDGE_SHARED_INTERFACE=" + plan.at("interface").get<std::string>() + "\n");
        writeAtomic(units_ / "opcbridge.service.d/31-redundancy-sessions.conf",
            "[Unit]\nWants=opcbridge-redundancy-sessions.service\nAfter=opcbridge-redundancy-sessions.service\n[Service]\nEnvironment=OPCBRIDGE_SHARED_SESSION_HOST=" +
            plan.at("shared_address").get<std::string>() + "\nEnvironment=OPCBRIDGE_SHARED_SESSION_SOCKET=/run/opcbridge-redundancy-sessions/session.sock\n");
        systemChecked({"systemctl", "daemon-reload"});
        systemChecked({"systemctl", "enable", "opcbridge-redundancy-sessions.service"});
        systemChecked({"systemctl", "restart", "opcbridge-redundancy-sessions.service"});
        systemChecked({"systemctl", "restart", "opcbridge.service"});
        systemChecked({"systemctl", "enable", "--now", "opcbridge-redundancy-role.service"});
        systemChecked({"systemctl", "enable", "--now", "opcbridge-lab-screen-sync.service"});
        auto state = plan; state["phase"] = "enabled"; writeJson(root_ / "enrollment/activation.json", state);
        plan["ok"] = true; return plan;
    }

    Json activate(const Json &body)
    {
        const auto saved = readJson(root_ / "enrollment/plan.json");
        const auto config = readJson(root_ / "peer/etcd.json");
        if (config.at("name") != "peer1") throw std::invalid_argument("Enable redundancy from the server that enrolled the cluster.");
        if (!fs::exists(root_ / "enrollment/accounts.json")) throw std::invalid_argument("Choose and synchronize the account source before activation.");
        const auto accountState = readJson(root_ / "enrollment/accounts.json"); checkCluster(accountState);
        if (!accountState.value("shared_login_verified", false) && (body.value("username", std::string{}).empty() || body.value("password", std::string{}).empty()))
            throw std::invalid_argument("Enter the selected account source's credentials to verify login after activation.");
        Json request{{"cluster_identity", clusterIdentity()}, {"shared_address", ipv4(body.at("shared_address"))}, {"hostnames", saved.at("hostnames")}};
        activationPlan(request); peerRequest("/activation-check", request);
        peerRequest("/activation-guard", request, 60); prepareActivation(request);
        peerRequest("/activation-start", request, 100); startActivation(request);
        auto updated = saved; updated["addresses"][3] = request.at("shared_address"); writeJson(root_ / "enrollment/plan.json", updated);
        if (!accountState.value("shared_login_verified", false)) {
            try { accounts({{"source", accountState.at("source")}, {"username", body.at("username")}, {"password", body.at("password")}}, false); }
            catch (const std::exception &error) { throw std::invalid_argument(std::string("Redundancy roles are enabled, but account verification failed: ") + error.what()); }
        }
        return {{"ok", true}, {"enabled", true}, {"shared_address", request.at("shared_address")}, {"hostnames", saved.at("hostnames")}};
    }

private:
    void checkCluster(const Json &body) const
    { if (body.at("cluster_identity") != clusterIdentity()) throw std::invalid_argument("This request targets a different quorum cluster."); }
    Json activationState() const
    { const auto path = root_ / "enrollment/activation.json"; return fs::exists(path) ? readJson(path) : Json(nullptr); }
    bool guardReady() const
    {
        if (dependencies_.guard) return dependencies_.guard();
        try { const auto status = loopbackRequest(8080, "GET", "/redundancy/workspace-revision", nullptr, {}, 1);
            return status.status == 200 && !status.body.value("digest", std::string{}).empty(); }
        catch (const std::exception &) { return false; }
    }
    Json peerRequest(const std::string &path, const Json &body, int timeout = 100) const
    {
        if (dependencies_.remote) return dependencies_.remote(path, body, timeout);
        const auto config = readJson(root_ / "peer/etcd.json");
        const auto other = config.at("name") == "peer1" ? "peer2" : "peer1";
        return requireSuccess(authenticatedPeerRequest(root_ / "peer", members(config).at(other), "POST", path, body, {}, timeout));
    }
    std::string systemChecked(const std::vector<std::string> &arguments) const
    {
        const auto result = dependencies_.systemCommand(arguments);
        if (result.status) throw std::runtime_error("System command failed: " + arguments.front());
        return result.output;
    }
    fs::path root_, runtime_, units_;
    EnrollmentService &enrollment_;
    SetupDependencies dependencies_;
};
} // namespace opcbridge::redundancy
