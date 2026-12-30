#pragma once
#include "enrollment_service.h"
#include "replacement_manifest.h"

namespace opcbridge::redundancy {
struct ReplacementTargetDependencies {
    std::function<CommandResult(const std::vector<std::string> &)> systemCommand = [](const auto &args) { return command(args); };
    std::function<Json()> interfaces = [] { return Json::parse(checkedCommand({"ip", "-j", "-4", "address", "show"})); };
    std::function<bool()> guard = [] {
        try { const auto status = loopbackRequest(8080, "GET", "/redundancy/workspace-revision", nullptr, {}, 1);
            return status.status == 200 && !status.body.value("digest", std::string{}).empty(); }
        catch (const std::exception &) { return false; }
    };
    std::function<void()> wait = [] { std::this_thread::sleep_for(std::chrono::seconds(1)); };
};
class ReplacementTarget {
public:
    ReplacementTarget(fs::path root, fs::path units, EnrollmentService &enrollment, ReplacementTargetDependencies dependencies = {})
        : root_(std::move(root)), units_(std::move(units)), enrollment_(enrollment), dependencies_(std::move(dependencies)) {}
    Json install(const Json &body)
    {
        const auto config = validateBundle("peer", body, true);
        const auto &manifest = body.at("replacement");
        const auto member = config.at("name").get<std::string>();
        if (manifest.at("replacement_member") != member || !body.contains("recovery") ||
            body.at("recovery").at("member_certificates") != manifest.at("member_certificates")) throw std::invalid_argument("Invalid replacement credential bundle.");
        validateReplacementManifest(manifest, config, body.at("files").at("ca.crt"), body.at("files").at("member.crt"));
        RecoveryAuthority::validate(body.at("recovery"), body.at("files").at("ca.crt"));
        EnrollmentStore::validateCredentials("peer", body, true);
        const auto id = manifest.at("operation_id").get<std::string>();
        const auto digest = sha256(body.dump());
        const auto journal = root_ / "enrollment/replacement-target.json", hold = root_ / "enrollment/replacement-hold.json";
        if (fs::exists(journal)) {
            const auto saved = readJson(journal);
            if (saved.at("operation_id") != id || saved.at("request_digest") != digest) throw std::invalid_argument("This server already has a different replacement operation.");
            if (saved.value("phase", "") != "preparing" && saved.value("phase", "") != "guarded" && saved.value("phase", "") != "quorum_joining")
                throw std::invalid_argument("This replacement has already advanced beyond enrollment.");
            if (saved.value("phase", "") != "preparing" && !fs::exists(hold)) throw std::invalid_argument("This server has already been admitted. Enrollment cannot be replayed.");
        } else {
            if (enrollment_.identity().value("enrolled", true) || fs::exists(root_ / "role.env")) throw std::invalid_argument("Replacement enrollment requires a fresh installation.");
            createPrivateDirectory(root_ / "enrollment");
            writeJson(journal, {{"operation_id", id}, {"request_digest", digest}, {"phase", "preparing"}});
        }
        std::string interface;
        const auto address = manifest.at("addresses").at(member).get<std::string>();
        for (const auto &item : dependencies_.interfaces()) for (const auto &row : item.value("addr_info", Json::array())) if (row.value("local", "") == address) {
            in_addr ip{}, vip{}; inet_pton(AF_INET, address.c_str(), &ip); inet_pton(AF_INET, manifest.at("shared_address").get<std::string>().c_str(), &vip);
            const auto prefix = row.at("prefixlen").get<int>(); if (prefix < 1 || prefix > 30) continue;
            const auto mask = static_cast<std::uint32_t>(0xffffffffu << (32 - prefix));
            const auto numeric = ntohl(vip.s_addr), network = ntohl(ip.s_addr) & mask;
            if ((numeric & mask) == network && numeric != network && numeric != (network | ~mask)) interface = item.at("ifname");
        }
        if (interface.empty() || interface == "lo" || !std::regex_match(interface, std::regex("[a-zA-Z0-9_.-]+"))) throw std::invalid_argument("The replacement does not own a usable interface for the shared IP.");
        if (!std::regex_match(hold.string(), std::regex("/[a-zA-Z0-9_./-]+"))) throw std::invalid_argument("Unsupported replacement hold path.");
        // Persist the hold before any service or credential mutation. The drop-in
        // prevents normal role-service startup after a reboot or installer run.
        writeJson(hold, {{"operation_id", id}, {"phase", "restoration_required"}});
        fs::create_directories(units_ / "opcbridge-redundancy-role.service.d");
        writeAtomic(units_ / "opcbridge-redundancy-role.service.d/40-replacement-hold.conf", "[Unit]\nConditionPathExists=!" + hold.string() + "\n");
        run({"systemctl", "disable", "--now", "opcbridge-redundancy-role.service"});
        enrollment_.installCredentials(body, true);
        fs::create_directories(units_ / "opcbridge.service.d");
        writeAtomic(units_ / "opcbridge.service.d/30-redundancy-lab.conf", "[Service]\nEnvironment=OPCBRIDGE_REDUNDANCY_AUTHORITY_FILE=/run/opcbridge-io-grant\n");
        writeAtomic(units_ / "opcbridge.service.d/31-redundancy-sessions.conf", "[Unit]\nWants=opcbridge-redundancy-sessions.service\nAfter=opcbridge-redundancy-sessions.service\n[Service]\nEnvironment=OPCBRIDGE_SHARED_SESSION_HOST=" + manifest.at("shared_address").get<std::string>() + "\nEnvironment=OPCBRIDGE_SHARED_SESSION_SOCKET=/run/opcbridge-redundancy-sessions/session.sock\n");
        writeAtomic(root_ / "role.env", "OPCBRIDGE_MEMBER_DIR=" + Json((root_ / "peer").string()).dump() + "\nOPCBRIDGE_SHARED_IP=" + manifest.at("shared_address").get<std::string>() + "\nOPCBRIDGE_SHARED_INTERFACE=" + interface + "\n");
        applyReplacementMetadata(root_, "peer", manifest);
        run({"systemctl", "daemon-reload"});
        run({"systemctl", "restart", "opcbridge.service"});
        bool guarded = false;
        for (int attempt = 0; attempt < 15; ++attempt) { if (dependencies_.guard()) { guarded = true; break; } dependencies_.wait(); }
        if (!guarded) throw std::runtime_error("The replacement I/O guard could not be confirmed. The role remains held; retry enrollment.");
        writeJson(journal, {{"operation_id", id}, {"request_digest", digest}, {"phase", "guarded"}});
        run({"systemctl", "enable", "--now", "opcbridge-quorum@peer.service"});
        run({"systemctl", "enable", "--now", "opcbridge-lab-screen-sync.service"});
        writeJson(journal, {{"operation_id", id}, {"request_digest", digest}, {"phase", "quorum_joining"}});
        return {{"ok", true}, {"member", member}, {"hostname", localHostname()}, {"phase", "quorum_joining"}, {"role_held", true}};
    }
private:
    void run(const std::vector<std::string> &args) const { if (dependencies_.systemCommand(args).status) throw std::runtime_error("The replacement service step failed; its role remains held."); }
    fs::path root_, units_;
    EnrollmentService &enrollment_;
    ReplacementTargetDependencies dependencies_;
};
} // namespace opcbridge::redundancy
