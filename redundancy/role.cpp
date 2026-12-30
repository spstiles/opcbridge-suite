#include <nlohmann/json.hpp>
#include "../opcbridge/httplib.h"
#include <openssl/evp.h>
#include "switchover.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <utility>
#include <vector>
#include <unistd.h>

extern char **environ;

namespace {
using Json = nlohmann::json;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Millis = std::int64_t;

constexpr auto rolePrefix = "/opcbridge/lab/role/";
constexpr auto activeKey = "/opcbridge/lab/role/active";
constexpr auto lastActiveKey = "/opcbridge/lab/role/last-active";
constexpr auto workspacePlanKey = "/opcbridge/lab/role/workspace-plan";
constexpr auto workspaceRequiredKey = "/opcbridge/lab/role/workspace-required";
constexpr auto grantPath = "/run/opcbridge-io-grant";
constexpr auto handoffKey = opcbridge::redundancy::handoffKey;
constexpr auto handoffAckKey = opcbridge::redundancy::handoffAckKey;
constexpr int leaseSeconds = 10;
constexpr Millis grantMillis = 4000;
volatile std::sig_atomic_t stopping = 0;

Millis bootMillis()
{
    timespec timestamp{};
    if (clock_gettime(CLOCK_BOOTTIME, &timestamp) != 0)
        throw std::runtime_error("Cannot read boot clock");
    return timestamp.tv_sec * 1000 + timestamp.tv_nsec / 1000000;
}

std::string decode(const std::string &input)
{
    if (input.empty()) return {};
    if (input.size() % 4 != 0) throw std::runtime_error("Invalid etcd base64");
    std::string output(input.size(), '\0');
    auto size = EVP_DecodeBlock(reinterpret_cast<unsigned char *>(output.data()),
        reinterpret_cast<const unsigned char *>(input.data()), static_cast<int>(input.size()));
    if (size < 0) throw std::runtime_error("Invalid etcd base64");
    if (input.back() == '=') --size;
    if (input[input.size() - 2] == '=') --size;
    output.resize(size);
    return output;
}

Millis number(const Json &object, const char *key)
{
    const auto field = object.find(key);
    if (field == object.end()) return 0;
    if (field->is_string()) return std::stoll(field->get<std::string>());
    return field->get<Millis>();
}

int runCommand(const std::vector<std::string> &arguments, Millis timeout = 1000,
               FILE *input = nullptr, FILE *output = nullptr)
{
    std::vector<char *> argv;
    for (const auto &argument : arguments) argv.push_back(const_cast<char *>(argument.c_str()));
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error != 0) return error;
    if (input) error = posix_spawn_file_actions_adddup2(&actions, fileno(input), STDIN_FILENO);
    if (!error && output) error = posix_spawn_file_actions_adddup2(&actions, fileno(output), STDOUT_FILENO);
    pid_t child{};
    if (!error) error = posix_spawnp(&child, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (error != 0) return error;
    const auto deadline = bootMillis() + timeout;
    int status = 0;
    while (bootMillis() < deadline) {
        const auto result = waitpid(child, &status, WNOHANG);
        if (result == child) return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (result < 0 && errno != EINTR) return -1;
        std::this_thread::sleep_for(20ms);
    }
    kill(child, SIGKILL);
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    return -1;
}

std::string leaseArgument(Millis lease)
{
    std::ostringstream output;
    output << std::hex << static_cast<std::uint64_t>(lease);
    return output.str();
}

class Etcd {
public:
    explicit Etcd(const fs::path &bundle)
    {
        std::ifstream input(bundle / "etcd.json");
        const auto config = Json::parse(input);
        member = config.at("name").get<std::string>();
        const auto endpoint = config.at("listen-client-urls").get<std::string>();
        const std::string prefix = "https://127.0.0.1:";
        const auto port = endpoint.substr(std::min(endpoint.size(), prefix.size()));
        if ((member != "peer1" && member != "peer2") || endpoint.compare(0, prefix.size(), prefix) != 0 ||
            port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos ||
            std::stoi(port) < 1 || std::stoi(port) > 65535)
            throw std::runtime_error("Expected a peer lab bundle with a local TLS etcd endpoint");
        command_ = {"etcdctl", "--endpoints=" + endpoint,
                    "--cacert=" + (bundle / "ca.crt").string(),
                    "--cert=" + (bundle / "member.crt").string(),
                    "--key=" + (bundle / "member.key").string(),
                    "--dial-timeout=1s", "--command-timeout=2200ms", "--write-out=json"};
    }

    Json request(std::initializer_list<std::string> args, const std::string &body = {}) const
    {
        auto command = command_;
        command.insert(command.end(), args);
        const auto closeFile = [](FILE *file) { fclose(file); };
        using File = std::unique_ptr<FILE, decltype(closeFile)>;
        File output(tmpfile(), closeFile);
        File input(body.empty() ? nullptr : tmpfile(), closeFile);
        if (!output || (!body.empty() && !input)) throw std::runtime_error("Cannot create etcdctl streams");
        if (input) {
            if (fwrite(body.data(), 1, body.size(), input.get()) != body.size() ||
                fflush(input.get()) != 0 || fseek(input.get(), 0, SEEK_SET) != 0)
                throw std::runtime_error("Cannot prepare etcd transaction");
        }
        if (runCommand(command, 2600, input.get(), output.get()) != 0)
            throw std::runtime_error("etcdctl " + *args.begin() + " did not complete");
        if (fseek(output.get(), 0, SEEK_SET) != 0) throw std::runtime_error("Cannot read etcdctl output");
        std::string response;
        char buffer[16384];
        while (const auto size = fread(buffer, 1, sizeof(buffer), output.get())) {
            if (response.size() + size > 8 * 1024 * 1024) throw std::runtime_error("Invalid etcdctl response size");
            response.append(buffer, size);
        }
        if (ferror(output.get())) throw std::runtime_error("Cannot read etcdctl output");
        return Json::parse(response);
    }

    Json roles() const
    {
        const auto range = request({"get", rolePrefix, "--prefix", "--consistency=l"});
        auto records = Json::object();
        for (const auto &record : range.value("kvs", Json::array()))
            records[decode(record.at("key").get<std::string>())] = record;
        return records;
    }

    std::string member;

private:
    std::vector<std::string> command_;
};

Json record(const Json &records, const char *key)
{
    return records.value(key, Json::object());
}

std::string value(const Json &item)
{
    return decode(item.value("value", std::string{}));
}

std::string revisionMatches(const char *key, const Json &item)
{
    return std::string("mod(\"") + key + "\") = \"" + std::to_string(number(item, "mod_revision")) + "\"\n";
}

bool workspaceReadyForTakeover(const Json &planRecord, const Json &requiredRecord)
{
    auto required = value(requiredRecord);
    if (requiredRecord.empty()) {
        if (planRecord.empty()) return true;
        const auto plan = Json::parse(decode(value(planRecord)));
        const auto phase = plan.at("phase").get<std::string>();
        if (phase == "validated") return true;
        if (phase != "committed" && phase != "applied") throw std::runtime_error("Unknown Workspace plan phase");
        required = plan.at("candidate_revision").get<std::string>();
    }
    if (required.size() != 64 || required.find_first_not_of("0123456789abcdef") != std::string::npos)
        throw std::runtime_error("Invalid committed Workspace revision");

    httplib::Client bridge("127.0.0.1", 8080);
    bridge.set_connection_timeout(0, 250000);
    bridge.set_read_timeout(0, 500000);
    bridge.set_write_timeout(0, 250000);
    const auto response = bridge.Get("/redundancy/workspace-revision");
    if (!response || response->status != 200) return false;
    const auto status = Json::parse(response->body);
    return status.value("ready_for_takeover", false) && status.value("digest", std::string{}) == required;
}

bool handoffLocalReady(const std::string &request)
{
    httplib::Client peer("127.0.0.1", 2382);
    peer.set_connection_timeout(0, 250000); peer.set_read_timeout(2); peer.set_write_timeout(0, 250000);
    const auto response = peer.Get(("/switchover-proof?request=" + request).c_str());
    if (!response || response->status != 200) return false;
    try {
        const auto proof = Json::parse(response->body);
        return proof.value("ready", false) && proof.value("request", "") == request;
    } catch (const std::exception &) { return false; }
}

#include "session_broker.h"

class LocalAuthority {
public:
    LocalAuthority(std::string address, std::string interface)
        : address_(std::move(address)), cidr_(address_ + "/32"), interface_(std::move(interface))
    {
        in_addr parsed{};
        if (inet_pton(AF_INET, address_.c_str(), &parsed) != 1)
            throw std::runtime_error("Shared IP must be IPv4");
        const auto host = ntohl(parsed.s_addr);
        if (host == 0 || host == 0xffffffff || (host >> 24) == 127 || (host >> 28) >= 14)
            throw std::runtime_error("Shared IP must be a unicast network address");
        if (interface_.empty() || interface_ == "." || interface_ == ".." || interface_ == "lo" ||
            interface_.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != std::string::npos ||
            !fs::exists(fs::path("/sys/class/net") / interface_))
            throw std::runtime_error("Select an existing network interface");
        std::ifstream bootId("/proc/sys/kernel/random/boot_id");
        if (!(bootId >> bootId_)) throw std::runtime_error("Cannot read boot ID");
        lock_ = open("/run/opcbridge-io-grant.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (lock_ < 0 || flock(lock_, LOCK_EX | LOCK_NB) != 0)
            throw std::runtime_error("Another role controller holds the local grant lock");
        fs::remove(grantPath);
    }

    ~LocalAuthority() { close(lock_); }

    void refresh(Millis revision, Millis leaseDeadline)
    {
        const auto started = bootMillis();
        if (revision <= 0 || (expires_ && (started >= expires_ || !fs::is_regular_file(grantPath))) ||
            leaseDeadline - started <= grantMillis + 1000)
            throw std::runtime_error("Local role grant elapsed or lease time is insufficient");

        if (!addressInstalled_) {
            const auto result = runCommand({"ip", "address", "add", cidr_, "dev", interface_,
                                            "valid_lft", "4", "preferred_lft", "4"});
            if (result < 0) addressUncertain_ = true;
            if (result != 0)
                throw std::runtime_error("Cannot add the shared IP");
            addressInstalled_ = true;
            (void)runCommand({"arping", "-U", "-q", "-c", "1", "-w", "1", "-I", interface_, address_});
        } else if (runCommand({"ip", "address", "change", cidr_, "dev", interface_,
                               "valid_lft", "4", "preferred_lft", "4"}) != 0) {
            throw std::runtime_error("Cannot renew the shared IP");
        }
        const auto deadline = std::min(started + grantMillis, leaseDeadline);
        if (bootMillis() >= deadline) throw std::runtime_error("Local role grant elapsed");
        publish(revision, deadline);
    }

    bool withdraw()
    {
        std::error_code error;
        fs::remove(grantPath, error);
        const bool addressWithdrawn = !addressInstalled_ ||
            runCommand({"ip", "address", "del", cidr_, "dev", interface_}) == 0;
        addressInstalled_ = false;
        // The bridge can still hold a cached ticket for the original deadline.
        while (expires_ > bootMillis()) std::this_thread::sleep_for(20ms);
        expires_ = 0;
        const bool safeToRelease = addressWithdrawn && !error && !addressUncertain_;
        addressUncertain_ = false;
        return safeToRelease;
    }

private:
    void publish(Millis revision, Millis deadline)
    {
        char path[] = "/run/.opcbridge-grant-XXXXXX";
        const int fd = mkstemp(path);
        if (fd < 0) throw std::runtime_error("Cannot create I/O grant");
        const std::string grant = bootId_ + " " + std::to_string(revision) + " " +
                                  std::to_string(deadline) + "\n";
        const bool written = write(fd, grant.data(), grant.size()) == static_cast<ssize_t>(grant.size()) &&
                             fchmod(fd, 0644) == 0;
        close(fd);
        if (!written || rename(path, grantPath) != 0) {
            unlink(path);
            throw std::runtime_error("Cannot publish I/O grant");
        }
        expires_ = deadline;
    }

    std::string address_, cidr_, interface_, bootId_;
    int lock_ = -1;
    bool addressInstalled_ = false;
    bool addressUncertain_ = false;
    Millis expires_ = 0;
};

void publishRoleStatus(const std::string &member, bool quorum, const std::string &active,
                       const std::string &detail, const std::string &sharedAddress = "")
{
    // The service creates this root-owned directory. CLI runs can still log to stdout.
    constexpr auto directory = "/run/opcbridge-redundancy-role";
    Json names = Json::object();
    try {
        std::ifstream file("/etc/opcbridge-quorum/member-names.json");
        if (file) file >> names;
    } catch (const std::exception &) {}
    const auto data = Json{{"member", member}, {"quorum_ok", quorum}, {"active_node", active}, {"switchover_protocol", 1},
                           {"active_hostname", names.value(active, active)},
                           {"detail", detail}, {"updated_ms", wallMillis()}, {"shared_address", sharedAddress}}.dump();
    char temporary[] = "/run/opcbridge-redundancy-role/.status-XXXXXX";
    const int fd = mkstemp(temporary);
    if (fd < 0) return;
    const bool written = write(fd, data.data(), data.size()) == static_cast<ssize_t>(data.size()) &&
                         fchmod(fd, 0644) == 0;
    close(fd);
    if (!written || rename(temporary, (std::string(directory) + "/status.json").c_str()) != 0)
        unlink(temporary);
}

struct RoleHooks {
    std::function<void(const std::string &, bool, const std::string &, const std::string &, const std::string &)> publish = publishRoleStatus;
    std::function<bool(const std::string &)> ready = handoffLocalReady;
    std::function<void()> wait = [] { std::this_thread::sleep_for(100ms); };
};

template <typename Client, typename Authority>
void runRole(const Client &etcd, Authority &local, const std::string &sharedAddress, const RoleHooks &hooks = {})
{
    Millis lease = 0;
    std::optional<Millis> vacantSince;
    std::string previous;
    auto report = [&](const std::string &message, bool quorum = false, const std::string &active = "") {
        if (message != previous) std::cout << etcd.member << ' ' << message << std::endl;
        previous = message;
        hooks.publish(etcd.member, quorum, active, message, sharedAddress);
    };
    auto revoke = [&] {
        const auto expiredLease = std::exchange(lease, 0);
        if (!local.withdraw() || !expiredLease) return;
        try {
            etcd.request({"lease", "revoke", leaseArgument(expiredLease)});
        } catch (const std::exception &) {
            // Without keepalives etcd will remove the active key.
        }
    };
    auto renew = [&](const Json &active) {
        if (number(active, "lease") != lease || value(active) != etcd.member)
            throw std::runtime_error("Could not confirm ownership");
        const auto started = bootMillis();
        const auto result = etcd.request({"lease", "keep-alive", "--once", leaseArgument(lease)});
        const auto ttl = number(result, "TTL");
        if (number(result, "ID") != lease || ttl <= 0 || ttl > leaseSeconds)
            throw std::runtime_error("Role lease expired");
        if (!stopping) local.refresh(number(active, "mod_revision"), started + (ttl - 1) * 1000);
    };
    while (!stopping) {
        bool quorum = false;
        try {
            const auto roles = etcd.roles();
            quorum = true;
            if (stopping) break;
            const auto active = record(roles, activeKey);
            const auto owner = value(active);
            const auto handoff = record(roles, handoffKey), ack = record(roles, handoffAckKey);
            const auto request = value(handoff);
            const auto intent = opcbridge::redundancy::parseHandoff(request);
            const bool fromOwner = opcbridge::redundancy::handoffFromOwner(intent, owner, number(active, "mod_revision"));
            const bool acknowledged = opcbridge::redundancy::handoffAcknowledged(request, value(ack));
            if (!opcbridge::redundancy::replacementRoleEligible(roles, etcd.member)) {
                revoke();
                vacantSince.reset();
                report("Waiting for replacement restoration", true, owner);
            } else if (!owner.empty()) {
                vacantSince.reset();
                if (lease && number(active, "lease") == lease) {
                    if (fromOwner && acknowledged) {
                        // Withdraw the shared IP and drain all admitted I/O tickets before releasing the lease.
                        revoke();
                        report("Releasing the active role for planned switchover", true);
                    } else {
                        renew(active);
                        if (!stopping) report("Active", true, etcd.member);
                    }
                } else {
                    if (lease) revoke();
                    if (fromOwner && intent.target == etcd.member && !acknowledged && hooks.ready(request)) {
                        const auto handoffLease = number(handoff, "lease");
                        if (handoffLease != 0) etcd.request({"txn"}, revisionMatches(activeKey, active) + revisionMatches(handoffKey, handoff) + "\n" +
                            "put " + handoffAckKey + " " + request + " --lease=" + leaseArgument(handoffLease) + "\n\n\n");
                    }
                    report("Standby", true, owner);
                }
            } else {
                if (lease) revoke();
                const auto now = bootMillis();
                if (!vacantSince) vacantSince = now;
                const auto last = record(roles, lastActiveKey);
                const auto plan = record(roles, workspacePlanKey);
                const auto required = record(roles, workspaceRequiredKey);
                const auto preferred = value(last).empty() ? "peer1" : value(last);
                if (acknowledged && intent.target != etcd.member) {
                    report("Waiting for the requested server to take over", true);
                } else if (!acknowledged && etcd.member != preferred && now - *vacantSince < 5000) {
                    report("Waiting for the active role", true);
                } else if (acknowledged && !hooks.ready(request)) {
                    report("Waiting for planned switchover readiness", true);
                } else if (!workspaceReadyForTakeover(plan, required)) {
                    report("Waiting for the committed Workspace revision", true);
                } else {
                    lease = number(etcd.request({"lease", "grant", std::to_string(leaseSeconds)}), "ID");
                    if (!lease) throw std::runtime_error("No role lease granted");
                    const auto transaction = etcd.request({"txn"},
                        revisionMatches(activeKey, active) + revisionMatches(lastActiveKey, last) +
                        revisionMatches(workspacePlanKey, plan) + revisionMatches(workspaceRequiredKey, required) +
                        revisionMatches(handoffKey, handoff) + revisionMatches(handoffAckKey, ack) +
                        revisionMatches(opcbridge::redundancy::replacementKey, record(roles, opcbridge::redundancy::replacementKey)) + "\n" +
                        "put " + activeKey + " " + etcd.member + " --lease=" + leaseArgument(lease) + "\n" +
                        "put " + lastActiveKey + " " + etcd.member + "\n" +
                        (!handoff.empty() ? "del " + std::string(handoffKey) + "\n" : std::string{}) +
                        (!ack.empty() ? "del " + std::string(handoffAckKey) + "\n" : std::string{}) + "\n\n");
                    if (transaction.value("succeeded", false)) {
                        renew(record(etcd.roles(), activeKey));
                        if (!stopping) report("Active", true, etcd.member);
                    } else {
                        revoke();
                        vacantSince.reset();
                    }
                }
            }
        } catch (const std::exception &error) {
            report(std::string("Unavailable: ") + error.what(), quorum);
            if (lease) revoke();
            vacantSince.reset();
        }
        for (int i = 0; !stopping && i < 10; ++i) hooks.wait();
    }
    if (lease) revoke();
    report("Role service stopped");
}
} // namespace

int main(int argc, char **argv)
{
    if (argc != 4) {
        std::cerr << "Usage: opcbridge-redundancy-role MEMBER_DIRECTORY SHARED_IPV4 INTERFACE\n"
                     "       opcbridge-redundancy-role --session-broker MEMBER_DIRECTORY SOCKET\n";
        return 2;
    }
    if (setenv("ETCDCTL_API", "3", 1) != 0) return 1;
    try {
        if (std::string(argv[1]) == "--session-broker") return runSessionBroker(Etcd(argv[2]), argv[3]);
        std::signal(SIGTERM, [](int) { stopping = 1; });
        std::signal(SIGINT, [](int) { stopping = 1; });
        const Etcd etcd(argv[1]);
        LocalAuthority local(argv[2], argv[3]);
        runRole(etcd, local, argv[2]);
    } catch (const std::exception &error) {
        if (std::string(argv[1]) != "--session-broker") publishRoleStatus("", false, "", error.what());
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
