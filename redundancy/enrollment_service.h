#pragma once

#include "native_http.h"
#include "recovery_authority.h"
#include "replacement_manifest.h"
#include <mutex>
#include <atomic>
#include <set>

namespace opcbridge::redundancy {
inline std::string localHostname()
{
    char name[256]{};
    if (gethostname(name, sizeof(name) - 1)) throw std::runtime_error("Could not read this server's hostname.");
    return name;
}
inline void createPrivateDirectory(const fs::path &directory)
{
    if (fs::is_symlink(directory)) throw std::invalid_argument("Configuration directories must not be symbolic links.");
    fs::create_directories(directory);
    if (chmod(directory.c_str(), 0700)) throw std::runtime_error("Could not protect configuration directory.");
}

inline void initializeNativeCluster(const fs::path &directory, const std::vector<std::string> &addresses)
{
    if (addresses.size() != 3 || std::set<std::string>(addresses.begin(), addresses.end()).size() != 3)
        throw std::invalid_argument("Each quorum member needs a different IPv4 address.");
    for (const auto &address : addresses) {
        const auto normalized = ipv4(address);
        in_addr value{}; inet_pton(AF_INET, normalized.c_str(), &value);
        const auto number = ntohl(value.s_addr);
        if ((number >> 24) == 0 || (number >> 24) == 127 || (number >> 28) >= 14)
            throw std::invalid_argument("Use each member's network address.");
    }
    if (fs::exists(directory)) throw std::invalid_argument("An interrupted certificate preparation needs review before starting another.");
    createPrivateDirectory(directory);
    checkedCommand({"openssl", "req", "-x509", "-newkey", "rsa:3072", "-nodes", "-sha256", "-days", "365",
        "-subj", "/CN=OPCBridge quorum CA", "-addext", "basicConstraints=critical,CA:TRUE",
        "-addext", "keyUsage=critical,keyCertSign,cRLSign", "-keyout", "ca.key", "-out", "ca.crt"}, directory);
    const std::vector<std::string> names{"peer1", "peer2", "witness"};
    std::string initial;
    for (std::size_t i = 0; i < names.size(); ++i) initial += (i ? "," : "") + names[i] + "=https://" + addresses[i] + ":2380";
    const auto token = "opcbridge-native-" + randomHex(16);
    const Json tls{{"cert-file", "member.crt"}, {"key-file", "member.key"}, {"trusted-ca-file", "ca.crt"}, {"client-cert-auth", true}};
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto &member = names[i];
        const auto memberDirectory = directory / member;
        createPrivateDirectory(memberDirectory);
        checkedCommand({"openssl", "req", "-new", "-newkey", "rsa:2048", "-nodes", "-subj", "/CN=" + member,
            "-keyout", "member.key", "-out", "member.csr"}, memberDirectory);
        writeAtomic(memberDirectory / "extensions", "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\n"
            "extendedKeyUsage=serverAuth,clientAuth\nsubjectAltName=IP:" + addresses[i] + ",IP:127.0.0.1\n");
        checkedCommand({"openssl", "x509", "-req", "-in", "member.csr", "-CA", "../ca.crt", "-CAkey", "../ca.key",
            "-CAcreateserial", "-out", "member.crt", "-days", "90", "-sha256", "-extfile", "extensions"}, memberDirectory);
        fs::remove(memberDirectory / "member.csr"); fs::remove(memberDirectory / "extensions");
        writeAtomic(memberDirectory / "ca.crt", readText(directory / "ca.crt"));
        const auto url = "https://" + addresses[i] + ":2380";
        writeJson(memberDirectory / "etcd.json", {{"name", member},
            {"data-dir", "/var/lib/opcbridge-quorum/" + std::string(member == "witness" ? "witness" : "peer")},
            {"listen-peer-urls", url}, {"initial-advertise-peer-urls", url}, {"listen-client-urls", "https://127.0.0.1:2379"},
            {"advertise-client-urls", "https://127.0.0.1:2379"}, {"initial-cluster", initial}, {"initial-cluster-state", "new"},
            {"initial-cluster-token", token}, {"client-transport-security", tls}, {"peer-transport-security", tls}});
        validateMemberCertificate(memberDirectory, member, addresses[i]);
        syncDirectory(memberDirectory);
    }
    syncDirectory(directory);
}

struct EnrollmentDependencies {
    std::function<Json()> interfaces = [] { return Json::parse(checkedCommand({"ip", "-j", "-4", "address", "show"})); };
    std::function<Json(const std::string &, const std::optional<std::string> &, const std::string &, const Json &)> bootstrap =
        [](const auto &address, const auto &code, const auto &path, const auto &body) { return bootstrapRequest(address, code, path, body); };
    std::function<void(const std::string &)> startServices = [](const auto &instance) {
        checkedCommand({"systemctl", "enable", "--now", "opcbridge-quorum@" + instance + ".service"});
        if (instance == "peer") checkedCommand({"systemctl", "enable", "--now", "opcbridge-lab-screen-sync.service"});
    };
    std::function<bool(const fs::path &)> quorum = [](const auto &directory) {
        try {
            const auto result = command({"etcdctl", "--endpoints=https://127.0.0.1:2379",
                "--cacert=" + (directory / "ca.crt").string(), "--cert=" + (directory / "member.crt").string(),
                "--key=" + (directory / "member.key").string(), "--dial-timeout=2s", "--command-timeout=3s",
                "endpoint", "health", "-w", "json"});
            if (result.status) return false;
            const auto rows = Json::parse(result.output);
            return rows.is_array() && !rows.empty() && std::all_of(rows.begin(), rows.end(), [](const auto &row) { return row.value("health", false); });
        } catch (const std::exception &) { return false; }
    };
};

class EnrollmentService {
public:
    using MaintenanceHandler = std::function<void()>;
    using SetupHandler = std::function<Json(const std::string &, const Json &)>;
    EnrollmentService(fs::path root, std::string instance, gid_t group, EnrollmentDependencies dependencies = {}, std::optional<gid_t> quorumGroup = std::nullopt)
        : root_(std::move(root)), instance_(std::move(instance)), group_(group), store_(root_, quorumGroup.value_or(group_)), dependencies_(std::move(dependencies))
    {
        if (instance_ != "peer" && instance_ != "witness") throw std::invalid_argument("Invalid installation type.");
    }
    ~EnrollmentService() { stop(); }
    void setMaintenanceHandler(MaintenanceHandler handler) { maintenanceHandler_ = std::move(handler); }
    void setSetupHandler(SetupHandler handler) { setupHandler_ = std::move(handler); }
    Json identity() const
    {
        Json result{{"ok", true}, {"hostname", localHostname()}, {"instance", instance_}, {"enrolled", store_.installed(instance_)}};
        if (instance_ == "witness") result["witness_replacement_protocol"] = 1;
        if (instance_ == "peer") {
            result["replacement_protocol"] = 3;
            if (!store_.installed(instance_)) result["interfaces"] = dependencies_.interfaces();
        }
        return result;
    }

    Json status() const
    {
        auto result = identity(); result["quorum"] = false;
        if (store_.installed(instance_)) {
            const auto config = readJson(root_ / instance_ / "etcd.json");
            const auto hosts = members(config);
            result["member"] = config.at("name");
            result["addresses"] = Json::array({hosts.at("peer1"), hosts.at("peer2"), hosts.at("witness"), ""});
            if (fs::exists(root_ / "member-names.json")) result["hostnames"] = readJson(root_ / "member-names.json");
            result["quorum"] = dependencies_.quorum(root_ / instance_);
        }
        if (fs::exists(root_ / "enrollment/plan.json")) {
            const auto plan = readJson(root_ / "enrollment/plan.json");
            result["addresses"] = plan.at("addresses"); result["hostnames"] = plan.at("hostnames");
        }
        if (fs::exists(root_ / "enrollment/activation.json")) {
            result["activation"] = readJson(root_ / "enrollment/activation.json");
            if (result.contains("addresses")) result["addresses"][3] = result["activation"].at("shared_address");
        }
        if (fs::exists(root_ / "enrollment/accounts.json")) result["accounts"] = readJson(root_ / "enrollment/accounts.json");
        if (instance_ == "peer" && fs::exists(root_ / "enrollment/replacement-target.json")) {
            const auto target = readJson(root_ / "enrollment/replacement-target.json");
            result["replacement_target"] = {{"operation_id", target.at("operation_id")}, {"phase", target.at("phase")}, {"role_held", fs::exists(root_ / "enrollment/replacement-hold.json")}};
        }
        if (instance_ == "peer" && store_.installed(instance_)) {
            result["recovery_ready"] = RecoveryAuthority(root_).available(readText(root_ / "peer/ca.crt"));
        }
        return result;
    }

    Json recovery(const std::string &action, const Json &body = nullptr)
    {
        if (instance_ != "peer" || !store_.installed(instance_)) throw std::invalid_argument("Enroll the server before preparing recovery.");
        const auto ca = readText(root_ / "peer/ca.crt");
        RecoveryAuthority authority(root_);
        if (action == "/recovery-install") { authority.install(body, ca); return {{"ok", true}, {"ready", true}}; }
        if (!authority.available(ca) && fs::exists(root_ / "enrollment/cluster/ca.key"))
            authority.install(RecoveryAuthority::fromInitialCluster(root_ / "enrollment/cluster"), ca);
        if (action == "/recovery-export") return {{"ok", true}, {"material", authority.load(ca)}};
        if (action == "/recovery-status") return {{"ok", true}, {"ready", authority.available(ca)}};
        throw std::invalid_argument("Unsupported recovery action.");
    }

    Json install(const Json &body)
    {
        installCredentials(body);
        dependencies_.startServices(instance_);
        return {{"ok", true}, {"hostname", localHostname()}, {"member", body.at("member")}};
    }
    Json installWitnessReplacement(const Json &body)
    {
        if (instance_ != "witness" || body.contains("recovery")) throw std::invalid_argument("Use a dedicated witness installation.");
        const auto config = validateBundle(instance_, body, true);
        const auto &manifest = body.at("replacement");
        if (manifest.at("replacement_member") != "witness") throw std::invalid_argument("This is not a witness replacement.");
        validateReplacementManifest(manifest, config, body.at("files").at("ca.crt"), body.at("files").at("member.crt"));
        installCredentials(body, true);
        writeJson(root_ / "member-names.json", manifest.at("hostnames"));
        writeJson(root_ / "peer-identities.json", RecoveryAuthority::fingerprints({{"member_certificates", manifest.at("member_certificates")}}));
        dependencies_.startServices(instance_);
        return {{"ok", true}, {"member", "witness"}, {"hostname", localHostname()}, {"operation_id", manifest.at("operation_id")}};
    }
    void installCredentials(const Json &body, bool replacement = false)
    {
        if (body.contains("recovery")) {
            if (instance_ != "peer") throw std::invalid_argument("Recovery signing credentials belong on OPCBridge servers only.");
            RecoveryAuthority::validate(body.at("recovery"), body.at("files").at("ca.crt"));
            if (body.at("recovery").at("member_certificates").at(body.at("member").get<std::string>()) != body.at("files").at("member.crt"))
                throw std::invalid_argument("Recovery credentials do not identify this server's certificate.");
        }
        store_.install(instance_, body, replacement);
        if (body.contains("recovery")) RecoveryAuthority(root_).install(body.at("recovery"), readText(root_ / "peer/ca.crt"));
    }

    Json enrollCluster(const Json &body)
    {
        if (instance_ != "peer") throw std::invalid_argument("Start enrollment from an OPCBridge server.");
        std::vector<std::string> addresses;
        for (const auto key : {"local_address", "other_address", "witness_address", "shared_address"})
            addresses.push_back(ipv4(body.at(key).get<std::string>()));
        if (std::set<std::string>(addresses.begin(), addresses.end()).size() != 4)
            throw std::invalid_argument("Use four distinct server, witness and shared addresses.");
        std::set<std::string> local;
        for (const auto &interface : dependencies_.interfaces())
            for (const auto &item : interface.value("addr_info", Json::array())) local.insert(item.at("local").template get<std::string>());
        if (!local.count(addresses[0]) || local.count(addresses[1]) || local.count(addresses[2]) || local.count(addresses[3]))
            throw std::invalid_argument("Verify this server's address and use an unassigned shared IP.");
        const auto code = body.at("other_code").get<std::string>();
        parsePairingCode(code);
        const auto other = dependencies_.bootstrap(addresses[1], code, "/identity", nullptr);
        const auto witness = dependencies_.bootstrap(addresses[2], std::nullopt, "/identity", nullptr);
        if (other.at("instance") != "peer" || witness.at("instance") != "witness")
            throw std::invalid_argument("Choose an OPCBridge server and a dedicated witness.");
        const auto planPath = root_ / "enrollment/plan.json";
        Json plan;
        if (fs::exists(planPath)) {
            plan = readJson(planPath);
            if (plan.at("addresses") != addresses) throw std::invalid_argument("An enrollment is already prepared for other addresses.");
        } else {
            if (store_.installed(instance_) || other.at("enrolled") == true || witness.at("enrolled") == true)
                throw std::invalid_argument("One of these machines is already enrolled. Use the existing cluster.");
            initializeNativeCluster(root_ / "enrollment/cluster", {addresses[0], addresses[1], addresses[2]});
            plan = {{"addresses", addresses}, {"hostnames", {{"peer1", localHostname()}, {"peer2", other.at("hostname")}, {"witness", witness.at("hostname")}}}};
            writeJson(planPath, plan);
        }
        const auto bundle = [&](const std::string &member) {
            Json files = Json::object();
            for (const auto &name : bundleFiles) files[name] = readText(root_ / "enrollment/cluster" / member / name);
            Json result{{"member", member}, {"files", files}};
            if (member != "witness") result["recovery"] = RecoveryAuthority::fromInitialCluster(root_ / "enrollment/cluster");
            return result;
        };
        dependencies_.bootstrap(addresses[2], std::nullopt, "/enroll", bundle("witness"));
        dependencies_.bootstrap(addresses[1], code, "/enroll", bundle("peer2"));
        install(bundle("peer1"));
        return status();
    }

    std::string pairingCode() const
    {
        const auto text = readText(root_ / "enrollment/tls.crt");
        std::unique_ptr<BIO, decltype(&BIO_free)> input(BIO_new_mem_buf(text.data(), static_cast<int>(text.size())), BIO_free);
        std::unique_ptr<X509, decltype(&X509_free)> certificate(input ? PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr) : nullptr, X509_free);
        return certificateFingerprint(certificate.get()) + "." + token_;
    }

    void bind(const fs::path &runtime, const std::string &host = "0.0.0.0", int port = 2383)
    {
        createPrivateDirectory(root_ / "enrollment");
        const auto state = root_ / "enrollment";
        if (!fs::exists(state / "tls.crt") || !fs::exists(state / "tls.key")) {
            if (fs::exists(state / "tls.crt") || fs::exists(state / "tls.key"))
                throw std::invalid_argument("The enrollment certificate and key are incomplete.");
            checkedCommand({"openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "365", "-subj",
                "/CN=OPCBridge enrollment", "-keyout", "tls.key", "-out", "tls.crt"}, state);
        }
        if (!fs::exists(state / "token")) writeAtomic(state / "token", randomHex(16));
        token_ = readText(state / "token");
        while (!token_.empty() && std::isspace(static_cast<unsigned char>(token_.back()))) token_.pop_back();
        if (!std::regex_match(token_, std::regex("[0-9a-f]{32}"))) throw std::invalid_argument("Invalid enrollment credential state.");
        fs::create_directories(runtime);
        socket_ = runtime / "control.sock";
        if (instance_ == "peer") {
            writeAtomic(runtime / "accounts-token", randomHex(32), 0640);
            if (chown((runtime / "accounts-token").c_str(), static_cast<uid_t>(-1), group_))
                throw std::runtime_error("Could not protect account setup capability.");
        }
        control_ = std::make_unique<httplib::Server>();
        control_->set_address_family(AF_UNIX);
        remote_ = std::make_unique<httplib::SSLServer>((state / "tls.crt").c_str(), (state / "tls.key").c_str());
        if (!remote_->is_valid()) throw std::runtime_error("Could not load enrollment TLS credentials.");
        SSL_CTX_set_min_proto_version(remote_->ssl_context(), TLS1_2_VERSION);
        const auto configure = [&](httplib::Server &server, bool local) {
            server.set_payload_max_length(128 * 1024);
            server.set_read_timeout(100); server.set_write_timeout(100);
            server.new_task_queue = [] { return new httplib::ThreadPool(8, 32); };
            const auto handler = [&, local](const httplib::Request &request, httplib::Response &response) { handle(local, request, response); };
            server.Get("/.*", handler); server.Post("/.*", handler);
        };
        configure(*control_, true); configure(*remote_, false);
        if (fs::exists(socket_)) {
            struct stat info{};
            if (lstat(socket_.c_str(), &info) || !S_ISSOCK(info.st_mode)) throw std::invalid_argument("The enrollment socket path contains an unrelated file.");
            fs::remove(socket_);
        }
        if (!control_->bind_to_port(socket_.string(), 1) || chown(socket_.c_str(), static_cast<uid_t>(-1), group_) || chmod(socket_.c_str(), 0660))
            throw std::runtime_error("Could not bind the local enrollment socket.");
        if (port == 0) port_ = remote_->bind_to_any_port(host);
        else if (remote_->bind_to_port(host, port)) port_ = port;
        if (port_ <= 0) throw std::runtime_error("Could not bind the enrollment TLS endpoint.");
    }
    int port() const { return port_; }
    const fs::path &socket() const { return socket_; }
    void listen()
    {
        if (!control_ || !remote_) throw std::runtime_error("Enrollment service is not bound.");
        std::thread local([&] { control_->listen_after_bind(); });
        std::thread maintenance([&] {
            while (!stopped_) {
                try { if (maintenanceHandler_) { std::lock_guard<std::mutex> lock(mutex_); maintenanceHandler_(); } } catch (const std::exception &) {}
                for (int i = 0; i < 30 && !stopped_; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        });
        try { remote_->listen_after_bind(); }
        catch (...) { stop(); local.join(); maintenance.join(); throw; }
        stop(); local.join(); maintenance.join();
    }
    void stop()
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        if (stopped_) return;
        stopped_ = true;
        if (remote_) remote_->stop();
        if (control_) control_->stop();
    }

private:
    void handle(bool local, const httplib::Request &request, httplib::Response &response)
    {
        try {
            const bool openWitness = instance_ == "witness" && ((request.method == "GET" && request.path == "/identity") ||
                (request.method == "POST" && (request.path == "/enroll" || request.path == "/witness-replacement-enroll")));
            if (!local && !openWitness && !constantEqual(request.get_header_value("Authorization"), "Bearer " + token_)) {
                jsonReply(response, {{"ok", false}, {"error", "The pairing code is incorrect."}}, 403); return;
            }
            if (request.method == "GET" && request.path == "/identity") { jsonReply(response, identity()); return; }
            if (local && request.method == "GET" && request.path == "/status") {
                auto result = status(); result["pairing_code"] = pairingCode(); jsonReply(response, result); return;
            }
            // Status must remain responsive while an enrollment/guard request
            // is waiting on another service. It reads atomic files and quorum;
            // it does not take the mutation lock or perform an execution step.
            if (local && instance_ == "peer" && request.method == "POST" &&
                (request.path == "/replacement-status" || request.path == "/witness-replacement-status") && setupHandler_) {
                jsonReply(response, setupHandler_(request.path, Json::object())); return;
            }
            if (request.method != "POST" || request.body.empty()) throw std::invalid_argument("Invalid enrollment request.");
            const auto body = Json::parse(request.body);
            std::lock_guard<std::mutex> lock(mutex_);
            Json result;
            if (request.path == "/witness-replacement-enroll" && instance_ == "witness") result = installWitnessReplacement(body);
            else if (request.path == "/enroll") result = install(body);
            else if (request.path == "/replacement-enroll" && instance_ == "peer" && setupHandler_) result = setupHandler_(request.path, body);
            else if (local && request.path == "/cluster") result = enrollCluster(body);
            else if (local && request.path.rfind("/recovery-", 0) == 0) result = recovery(request.path, body);
            else if (local && instance_ == "peer" && setupHandler_ &&
                     (request.path.rfind("/accounts", 0) == 0 || request.path.rfind("/activation", 0) == 0 || (request.path.rfind("/replacement-", 0) == 0 || request.path.rfind("/witness-replacement-", 0) == 0))) result = setupHandler_(request.path, body);
            else throw std::invalid_argument("Unsupported enrollment action.");
            jsonReply(response, result);
        } catch (const Json::exception &) {
            jsonReply(response, {{"ok", false}, {"error", "The enrollment request has missing or invalid fields."}}, 400);
        } catch (const std::invalid_argument &error) {
            jsonReply(response, {{"ok", false}, {"error", error.what()}}, 400);
        } catch (const std::exception &) {
            const auto message = request.path.rfind("/accounts", 0) == 0
                ? "Account setup could not confirm the enrolled peer or the local SCADA service. Verify both servers are updated and reachable on TCP 2381."
                : request.path.rfind("/activation", 0) == 0
                    ? "Activation could not finish. Verify both servers are reachable and retry with the same shared IP."
                    : request.path.rfind("/witness-replacement-", 0) == 0
                        ? "Witness replacement could not finish. Verify both servers and the replacement witness are reachable, then retry the same operation."
                    : request.path.rfind("/replacement-", 0) == 0
                        ? "Replacement is paused. Its role remains held; verify services and retry the same operation."
                        : "Enrollment could not finish. Verify the services are reachable and retry the same setup.";
            jsonReply(response, {{"ok", false}, {"error", message}}, 503);
        }
    }
    fs::path root_, socket_;
    std::string instance_, token_;
    gid_t group_;
    EnrollmentStore store_;
    EnrollmentDependencies dependencies_;
    SetupHandler setupHandler_;
    MaintenanceHandler maintenanceHandler_;
    std::mutex mutex_, lifecycleMutex_;
    std::atomic<bool> stopped_{false};
    std::unique_ptr<httplib::Server> control_;
    std::unique_ptr<httplib::SSLServer> remote_;
    int port_ = -1;
};
} // namespace opcbridge::redundancy
