#pragma once
#include "native_common.h"
namespace opcbridge::redundancy {
inline constexpr auto activeRoleKey = "/opcbridge/lab/role/active";
class NativeEtcd {
public:
    using Request = std::function<Json(const std::vector<std::string> &, const std::string &)>;
    explicit NativeEtcd(fs::path directory, std::function<Json()> reader = {}, Transaction transaction = {}, Request requester = {})
        : directory_(std::move(directory)), reader_(std::move(reader)), transaction_(std::move(transaction)), requester_(std::move(requester)) {}
    Json request(const std::vector<std::string> &arguments, const std::string &input = {}) const
    {
        if (requester_) return requester_(arguments, input);
        std::vector<std::string> commandLine{"etcdctl", "--endpoints=https://127.0.0.1:2379",
            "--cacert=" + (directory_ / "ca.crt").string(), "--cert=" + (directory_ / "member.crt").string(),
            "--key=" + (directory_ / "member.key").string(), "--dial-timeout=1s", "--command-timeout=3s", "--write-out=json"};
        commandLine.insert(commandLine.end(), arguments.begin(), arguments.end());
        const auto result = command(commandLine, {}, input, std::chrono::seconds(5));
        if (result.status) throw std::runtime_error("Could not confirm quorum.");
        return Json::parse(result.output);
    }
    Json records() const
    {
        if (reader_) return reader_();
        const auto response = request({"get", "/opcbridge/lab/role/", "--prefix", "--consistency=l"});
        Json result = Json::object();
        for (const auto &row : response.value("kvs", Json::array())) result[base64Decode(row.at("key"))] = row;
        return result;
    }
    bool transaction(const std::vector<std::string> &compares, const std::vector<std::string> &writes) const
    {
        if (transaction_) return transaction_(compares, writes);
        std::string input;
        for (const auto &entry : compares) input += entry + "\n";
        input += "\n";
        for (const auto &entry : writes) input += entry + "\n";
        input += "\n\n";
        return request({"txn"}, input).value("succeeded", false);
    }
private:
    fs::path directory_;
    std::function<Json()> reader_;
    Transaction transaction_;
    Request requester_;
};
struct ActiveRole {
    std::string owner;
    std::int64_t revision = 0;
    bool operator==(const ActiveRole &other) const { return owner == other.owner && revision == other.revision; }
    bool operator!=(const ActiveRole &other) const { return !(*this == other); }
};
inline ActiveRole currentRole(const NativeEtcd &etcd)
{
    const auto records = etcd.records();
    if (!records.contains(activeRoleKey)) return {};
    const auto row = records.at(activeRoleKey);
    const auto owner = base64Decode(row.at("value"));
    if (owner != "peer1" && owner != "peer2") throw std::runtime_error("Invalid active peer record.");
    return {owner, recordRevision(row)};
}
} // namespace opcbridge::redundancy
