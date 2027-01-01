#pragma once

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <cstdint>
#include <functional>
#include <limits>
#include <regex>
#include <stdexcept>
#include <string>
#include <vector>

namespace opcbridge::redundancy {
using Json = nlohmann::json;
inline constexpr auto replacementKey = "/opcbridge/lab/role/replacement";
inline constexpr auto planKey = "/opcbridge/lab/role/workspace-plan";
inline constexpr auto requiredKey = "/opcbridge/lab/role/workspace-required";
inline constexpr auto controlPlanKey = "/opcbridge/lab/role/control-plan";
using Transaction = std::function<bool(const std::vector<std::string> &, const std::vector<std::string> &)>;

inline std::string base64Encode(const std::string &input)
{
    if (input.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        throw std::invalid_argument("Encoded value is too large.");
    std::string output(4 * ((input.size() + 2) / 3) + 1, '\0');
    const auto count = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(output.data()),
        reinterpret_cast<const unsigned char *>(input.data()), static_cast<int>(input.size()));
    if (count < 0) throw std::invalid_argument("Could not encode value.");
    output.resize(static_cast<std::size_t>(count));
    return output;
}

inline std::string base64Decode(const std::string &input)
{
    if (input.empty()) return {};
    if (input.size() % 4 || input.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        throw std::invalid_argument("Invalid encoded value.");
    std::string output(3 * input.size() / 4, '\0');
    auto count = EVP_DecodeBlock(reinterpret_cast<unsigned char *>(output.data()),
        reinterpret_cast<const unsigned char *>(input.data()), static_cast<int>(input.size()));
    if (count < 0) throw std::invalid_argument("Invalid encoded value.");
    if (input.back() == '=') --count;
    if (input[input.size() - 2] == '=') --count;
    if (count < 0) throw std::invalid_argument("Invalid encoded value.");
    output.resize(static_cast<std::size_t>(count));
    if (base64Encode(output) != input) throw std::invalid_argument("Invalid encoded value.");
    return output;
}

inline std::int64_t recordRevision(const Json &record)
{
    if (!record.contains("mod_revision")) return 0;
    const auto &value = record.at("mod_revision");
    if (value.is_string()) {
        const auto text = value.get<std::string>();
        if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos)
            throw std::invalid_argument("Invalid Workspace revision.");
        return std::stoll(text);
    }
    if ((!value.is_number_integer() && !value.is_number_unsigned()) || value.is_boolean())
        throw std::invalid_argument("Invalid Workspace revision.");
    if (value.is_number_unsigned() && value.get<std::uint64_t>() > static_cast<std::uint64_t>(INT64_MAX))
        throw std::invalid_argument("Invalid Workspace revision.");
    const auto result = value.get<std::int64_t>();
    if (result < 0) throw std::invalid_argument("Invalid Workspace revision.");
    return result;
}

inline Json workspacePlanPayload(const Json &intent)
{
    const auto &bases = intent.at("expected_revisions");
    if (!bases.is_object() || bases.size() != 2 || !bases.contains("peer1") || !bases.contains("peer2"))
        throw std::invalid_argument("The applied revision of each peer is required.");
    static const std::regex operation("[a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12}");
    static const std::regex digest("[a-f0-9]{64}");
    const auto id = intent.at("operation_id").get<std::string>();
    if (!std::regex_match(id, operation)) throw std::invalid_argument("A valid Workspace operation ID is required.");
    for (const auto &value : {bases.at("peer1"), bases.at("peer2"), intent.at("candidate_revision")}) {
        if (!value.is_string() || !std::regex_match(value.get<std::string>(), digest))
            throw std::invalid_argument("The Workspace revision is invalid.");
    }
    const auto &epoch = intent.at("authority_revision");
    if (!epoch.is_number_integer() || epoch.is_boolean() || recordRevision({{"mod_revision", epoch}}) <= 0)
        throw std::invalid_argument("The active role revision is required.");
    return {{"operation_id", id}, {"authority_revision", epoch}, {"expected_revisions", bases},
            {"candidate_revision", intent.at("candidate_revision")}};
}

inline Json readWorkspacePlan(const Json &record)
{
    if (record.empty() || record.is_null()) return nullptr;
    return Json::parse(base64Decode(base64Decode(record.at("value").get<std::string>())));
}

inline Json readControlPlan(const Json &records)
{ return readWorkspacePlan(records.value(controlPlanKey, Json::object())); }
inline bool controlPlanPending(const Json &records)
{
    const auto plan = readControlPlan(records);
    return !plan.is_null() && plan.at("phase") != "completed" && plan.at("phase") != "cancelled";
}
inline bool replacementPending(const Json &records)
{
    const auto plan = readWorkspacePlan(records.value(replacementKey, Json::object()));
    return !plan.is_null() && plan.value("phase", "") != "cancelled" && plan.value("phase", "") != "completed";
}

inline bool replacementRoleEligible(const Json &records, const std::string &member)
{
    const auto plan = readWorkspacePlan(records.value(replacementKey, Json::object()));
    if (plan.is_null()) return true;
    const auto phase = plan.value("phase", "");
    if (phase == "prepared" || phase == "cancelled" || phase == "completed") return true;
    if (plan.value("kind", "") == "witness") {
        if (plan.at("failed_member") != "witness" || (plan.at("source_member") != "peer1" && plan.at("source_member") != "peer2")) throw std::runtime_error("Invalid witness replacement identity.");
        return member == "peer1" || member == "peer2";
    }
    const auto source = plan.at("source_member").get<std::string>(), target = plan.at("failed_member").get<std::string>();
    if ((source != "peer1" && source != "peer2") || (target != "peer1" && target != "peer2") || source == target)
        throw std::runtime_error("Invalid replacement role identities.");
    return member == source;
}

inline bool ownsRevision(const Json &active, const std::string &member, std::int64_t revision)
{
    return base64Decode(active.value("value", std::string{})) == member && recordRevision(active) == revision;
}

inline bool compareAndStore(const Json &plan, const std::string &activeKey, const Json &previous,
                           const Transaction &transaction, const std::vector<std::string> &extraWrites = {},
                           const std::vector<std::string> &extraCompares = {})
{
    std::vector<std::string> compares;
    if (!activeKey.empty()) compares.push_back("mod(\"" + activeKey + "\") = \"" +
        std::to_string(plan.at("authority_revision").get<std::int64_t>()) + "\"");
    compares.push_back("mod(\"" + std::string(planKey) + "\") = \"" + std::to_string(recordRevision(previous)) + "\"");
    compares.insert(compares.end(), extraCompares.begin(), extraCompares.end());
    std::vector<std::string> writes{"put " + std::string(planKey) + " " + base64Encode(plan.dump())};
    writes.insert(writes.end(), extraWrites.begin(), extraWrites.end());
    return transaction(compares, writes);
}

inline Json recordWorkspacePlan(const Json &intent, const std::string &member, const std::string &activeKey,
                                const Json &records, const Transaction &transaction)
{
    if (replacementPending(records)) throw std::runtime_error("Finish or cancel the server replacement before changing the Workspace.");
    if (controlPlanPending(records)) throw std::runtime_error("Finish or cancel Flow and Automation installation before changing the Workspace.");
    auto plan = workspacePlanPayload(intent);
    const auto previous = records.value(planKey, Json::object());
    if (!ownsRevision(records.value(activeKey, Json::object()), member, plan.at("authority_revision")))
        throw std::runtime_error("The active peer changed during validation. Prepare the change again.");
    plan["validated_by"] = member;
    plan["phase"] = "validated";
    auto current = readWorkspacePlan(previous);
    if (!current.is_null() && current.value("operation_id", std::string{}) == plan.at("operation_id")) {
        auto normalized = current;
        normalized["phase"] = "validated";
        if (normalized != plan) throw std::runtime_error("That Workspace operation ID already belongs to another proposal.");
        return current;
    }
    if (!current.is_null() && current.value("phase", std::string{}) == "committed")
        throw std::runtime_error("The committed Workspace change must finish before preparing another.");
    if (!compareAndStore(plan, activeKey, previous, transaction, {}, {
            "mod(\"" + std::string(controlPlanKey) + "\") = \"" + std::to_string(recordRevision(records.value(controlPlanKey, Json::object()))) + "\"",
            "mod(\"" + std::string(replacementKey) + "\") = \"" + std::to_string(recordRevision(records.value(replacementKey, Json::object()))) + "\""}))
        throw std::runtime_error("The active peer or Workspace plan changed during validation. Try again.");
    return plan;
}

inline Json commitWorkspacePlan(const Json &intent, const std::string &member, const std::string &activeKey,
                                const Json &records, const Transaction &transaction)
{
    if (replacementPending(records)) throw std::runtime_error("Finish or cancel the server replacement before applying the Workspace.");
    if (controlPlanPending(records)) throw std::runtime_error("Finish or cancel Flow and Automation installation before applying the Workspace.");
    const auto proposal = workspacePlanPayload(intent);
    const auto previous = records.value(planKey, Json::object());
    auto current = readWorkspacePlan(previous);
    if (current.is_null()) throw std::runtime_error("The Workspace proposal changed. Prepare the change again.");
    for (const auto &item : proposal.items())
        if (!current.contains(item.key()) || current.at(item.key()) != item.value())
            throw std::runtime_error("The Workspace proposal changed. Prepare the change again.");
    const auto phase = current.at("phase").get<std::string>();
    if (phase == "committed" || phase == "applied") return current;
    if (phase != "validated" || current.at("validated_by") != member ||
        !ownsRevision(records.value(activeKey, Json::object()), member, proposal.at("authority_revision")))
        throw std::runtime_error("The active peer changed before committing. Prepare the change again.");
    current["phase"] = "committed";
    if (!compareAndStore(current, activeKey, previous, transaction,
            {"put " + std::string(requiredKey) + " " + proposal.at("candidate_revision").get<std::string>()},
            {"mod(\"" + std::string(controlPlanKey) + "\") = \"" + std::to_string(recordRevision(records.value(controlPlanKey, Json::object()))) + "\"",
             "mod(\"" + std::string(replacementKey) + "\") = \"" + std::to_string(recordRevision(records.value(replacementKey, Json::object()))) + "\""}))
        throw std::runtime_error("The active peer or Workspace plan changed before committing. Try again.");
    return current;
}

inline Json completeWorkspacePlan(const std::string &operation, const Json &records, const Transaction &transaction)
{
    const auto previous = records.value(planKey, Json::object());
    auto current = readWorkspacePlan(previous);
    if (current.is_null() || current.at("operation_id") != operation ||
        (current.at("phase") != "committed" && current.at("phase") != "applied"))
        throw std::runtime_error("The committed Workspace operation changed.");
    if (current.at("phase") == "applied") return current;
    current["phase"] = "applied";
    if (!compareAndStore(current, {}, previous, transaction))
        throw std::runtime_error("The committed Workspace operation changed. Check its status and retry.");
    return current;
}
} // namespace opcbridge::redundancy
