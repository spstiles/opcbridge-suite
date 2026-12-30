#pragma once
#include "replacement_manifest.h"
#include "native_etcd.h"

namespace opcbridge::redundancy {
inline constexpr auto replacementWitnessCapabilityKey = "/opcbridge/lab/role/replacement-witness-capability";
inline constexpr auto replacementWitnessAckKey = "/opcbridge/lab/role/replacement-witness-ack";
inline std::string quorumIdHex(const Json &value)
{
    std::uint64_t id = 0;
    if (value.is_number_unsigned()) id = value.get<std::uint64_t>();
    else if (value.is_number_integer()) id = static_cast<std::uint64_t>(value.get<std::int64_t>());
    else if (value.is_string() && std::regex_match(value.get<std::string>(), std::regex("-?[0-9]+"))) id = std::stoull(value.get<std::string>());
    else throw std::invalid_argument("Invalid quorum member identifier.");
    if (!id) throw std::invalid_argument("Invalid quorum member identifier.");
    std::ostringstream stream; stream << std::hex << id; return stream.str();
}
class ReplacementWitness {
public:
    explicit ReplacementWitness(fs::path root, std::function<Json()> reader = {}, Transaction transaction = {}, NativeEtcd::Request requester = {})
        : root_(std::move(root)), etcd_(root_ / "witness", std::move(reader), std::move(transaction), std::move(requester)) {}
    void tick()
    {
        if (!fs::exists(root_ / "witness/etcd.json")) return;
        const auto ca = readText(root_ / "witness/ca.crt");
        const auto lease = quorumIdHex(etcd_.request({"lease", "grant", "12"}).at("ID"));
        etcd_.request({"put", replacementWitnessCapabilityKey,
            base64Encode(Json{{"protocol", 2}, {"cluster_identity", sha256(ca)}}.dump()), "--lease=" + lease});
        const auto records = etcd_.records();
        const auto record = records.value(replacementKey, Json::object());
        const auto plan = readWorkspacePlan(record);
        if (plan.is_null()) return;
        const auto phase = plan.value("phase", "");
        if (phase != "awaiting_witness" && phase != "adding_learner" && phase != "enrolling" && phase != "restoration_required") return;
        const auto &manifest = plan.at("manifest");
        if (plan.at("manifest_revision") != sha256(manifest.dump()) || manifest.at("operation_id") != plan.at("operation_id") ||
            manifest.at("source_member") != plan.at("source_member") || manifest.at("replacement_member") != plan.at("failed_member"))
            throw std::invalid_argument("The replacement manifest changed.");
        if (!ownsRevision(records.value(activeRoleKey, Json::object()), plan.at("source_member"), plan.at("authority_revision")))
            throw std::runtime_error("The replacement source no longer holds authority.");
        const auto membership = etcd_.request({"member", "list"}).at("members");
        if (!membership.is_array() || membership.size() < 2 || membership.size() > 3) throw std::invalid_argument("Unexpected quorum membership during witness update.");
        bool own = false, source = false;
        std::set<std::string> uniqueIds;
        for (const auto &entry : membership) {
            if (!uniqueIds.insert(quorumIdHex(entry.at("ID"))).second) throw std::invalid_argument("Duplicate quorum identities.");
            bool survivor = false;
            if (entry.at("ID") == plan.at("old_member_id")) throw std::invalid_argument("The retired quorum member is still present.");
            for (const auto &old : plan.at("quorum_members")) {
                if (old.at("name") == "witness" && entry.at("ID") == old.at("id") && entry.at("peerURLs") == old.at("peer_urls") && !entry.value("isLearner", false)) { own = true; survivor = true; }
                if (old.at("name") == plan.at("source_member") && entry.at("ID") == old.at("id") && entry.at("peerURLs") == old.at("peer_urls") && !entry.value("isLearner", false)) { source = true; survivor = true; }
            }
            if (!survivor && (phase == "awaiting_witness" || !entry.value("isLearner", false) || entry.at("peerURLs") != Json::array({"https://" + manifest.at("addresses").at(manifest.at("replacement_member").get<std::string>()).get<std::string>() + ":2380"}) ||
                (plan.contains("new_member_id") && entry.at("ID") != plan.at("new_member_id"))))
                throw std::invalid_argument("Unexpected replacement learner during witness update.");
        }
        if (!own || !source) throw std::invalid_argument("The surviving quorum identities changed.");
        const auto ack = readWorkspacePlan(records.value(replacementWitnessAckKey, Json::object()));
        if (!ack.is_null() && ack.value("operation_id", "") == plan.at("operation_id") && ack.value("manifest_revision", "") == plan.at("manifest_revision")) return;
        applyReplacementMetadata(root_, "witness", manifest);
        if (!etcd_.transaction({
            "mod(\"" + std::string(activeRoleKey) + "\") = \"" + std::to_string(plan.at("authority_revision").get<std::int64_t>()) + "\"",
            "mod(\"" + std::string(replacementKey) + "\") = \"" + std::to_string(recordRevision(record)) + "\""},
            {"put " + std::string(replacementWitnessAckKey) + " " + base64Encode(Json{{"operation_id", plan.at("operation_id")}, {"manifest_revision", plan.at("manifest_revision")}, {"phase", "metadata_applied"}}.dump())}))
            throw std::runtime_error("Replacement authority changed before witness acknowledgement.");
    }
private:
    fs::path root_;
    NativeEtcd etcd_;
};
} // namespace opcbridge::redundancy
