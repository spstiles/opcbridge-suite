#pragma once
#include "recovery_authority.h"

namespace opcbridge::redundancy {
inline std::string replacementCluster(const Json &addresses)
{
    std::string result;
    for (const auto member : {"peer1", "peer2", "witness"}) result += (result.empty() ? "" : ",") + std::string(member) + "=https://" + ipv4(addresses.at(member).get<std::string>()) + ":2380";
    return result;
}
inline void validateReplacementManifest(const Json &manifest, const Json &config, const std::string &ca, const std::string &ownCertificate)
{
    if (!std::regex_match(manifest.at("operation_id").get<std::string>(), std::regex("[0-9a-f]{32}"))) throw std::invalid_argument("Invalid replacement operation.");
    const auto source = manifest.at("source_member").get<std::string>(), target = manifest.at("replacement_member").get<std::string>();
    if ((source != "peer1" && source != "peer2") || (target != "peer1" && target != "peer2" && target != "witness") || source == target ||
        manifest.at("cluster_identity") != sha256(ca) || manifest.at("initial_cluster_token") != config.at("initial-cluster-token"))
        throw std::invalid_argument("Replacement does not belong to this cluster.");
    const auto &addresses = manifest.at("addresses"), &names = manifest.at("hostnames"), &roster = manifest.at("member_certificates");
    if (!addresses.is_object() || addresses.size() != 3 || !names.is_object() || names.size() != 3) throw std::invalid_argument("Incomplete replacement membership.");
    std::set<std::string> unique;
    const auto current = members(config);
    for (const auto member : {"peer1", "peer2", "witness"}) {
        const auto address = ipv4(addresses.at(member).get<std::string>());
        in_addr ip{}; inet_pton(AF_INET, address.c_str(), &ip); const auto number = ntohl(ip.s_addr);
        if ((number >> 24) == 0 || (number >> 24) == 127 || (number >> 28) >= 14 || !unique.insert(address).second ||
            (member != target && current.at(member) != address)) throw std::invalid_argument("Replacement changes an unrelated member address.");
        const auto name = names.at(member).get<std::string>();
        if (name.empty() || name.size() > 255 || std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; }))
            throw std::invalid_argument("Invalid replacement hostname.");
    }
    const auto shared = ipv4(manifest.at("shared_address").get<std::string>());
    if (!unique.insert(shared).second) throw std::invalid_argument("The shared IP must differ from member addresses.");
    RecoveryAuthority::validateRoster(ca, roster);
    auto retiredRoster = roster; retiredRoster[target] = manifest.at("retired_certificate");
    RecoveryAuthority::validateRoster(ca, retiredRoster);
    if (roster.at(config.at("name").get<std::string>()) != ownCertificate || roster.at(target) == retiredRoster.at(target))
        throw std::invalid_argument("Replacement certificate identities do not match this member.");
}
inline void applyReplacementMetadata(const fs::path &root, const std::string &instance, const Json &manifest)
{
    const auto file = root / instance / "etcd.json";
    auto config = readJson(file);
    validateReplacementManifest(manifest, config, readText(root / instance / "ca.crt"), readText(root / instance / "member.crt"));
    config["initial-cluster"] = replacementCluster(manifest.at("addresses"));
    struct stat original{};
    if (lstat(file.c_str(), &original) || !S_ISREG(original.st_mode)) throw std::invalid_argument("Invalid quorum configuration file.");
    // etcd runs under its dedicated group. Preserve that ownership before the
    // atomic rename, including if power is lost immediately after replacement.
    writeAtomic(file, config.dump(2) + "\n", original.st_mode & 0777, original.st_uid, original.st_gid);
    writeJson(root / "member-names.json", manifest.at("hostnames"));
    writeJson(root / "enrollment/plan.json", {{"addresses", Json::array({manifest.at("addresses").at("peer1"), manifest.at("addresses").at("peer2"), manifest.at("addresses").at("witness"), manifest.at("shared_address")})}, {"hostnames", manifest.at("hostnames")}});
    if (instance == "peer") {
        const auto identity = sha256("{\"ca\": " + Json(readText(root / "peer/ca.crt")).dump() + ", \"members\": " + config.at("initial-cluster").dump() + ", \"token\": " + config.at("initial-cluster-token").dump() + "}");
        for (const auto name : {"activation.json", "accounts.json"}) {
            const auto saved = root / "enrollment" / name;
            if (!fs::exists(saved)) continue;
            auto value = readJson(saved); value["cluster_identity"] = identity;
            if (std::string(name) == "accounts.json" && manifest.at("replacement_member") != "witness") value["shared_login_verified"] = false;
            writeJson(saved, value);
        }
    }
    writeJson(root / "peer-identities.json", RecoveryAuthority::fingerprints({{"member_certificates", manifest.at("member_certificates")}}));
    syncDirectory(file.parent_path()); syncDirectory(root / "enrollment"); syncDirectory(root);
}
} // namespace opcbridge::redundancy
