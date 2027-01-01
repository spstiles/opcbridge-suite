#include "../../redundancy/workspace_plan.h"
#include <iostream>

using namespace opcbridge::redundancy;
static int checks = 0;
void check(bool condition) { ++checks; if (!condition) throw std::runtime_error("Native Workspace plan check failed: " + std::to_string(checks)); }
template<class Function> void rejected(Function function) { bool failed = false; try { function(); } catch (const std::exception &) { failed = true; } check(failed); }

int main()
{
    try {
        constexpr auto activeKey = "/opcbridge/lab/role/active";
        const Json intent{{"operation_id", "12345678-1234-1234-1234-123456789abc"}, {"authority_revision", 7},
            {"expected_revisions", {{"peer1", std::string(64, 'a')}, {"peer2", std::string(64, 'b')}}},
            {"candidate_revision", std::string(64, 'c')}};
        Json records{{activeKey, {{"value", base64Encode("peer1")}, {"mod_revision", "7"}}}};
        int transactions = 0;
        std::vector<std::string> lastCompares, lastWrites;
        const Transaction transaction = [&](const auto &compares, const auto &writes) {
            ++transactions; lastCompares = compares; lastWrites = writes; return true;
        };
        const auto saved = recordWorkspacePlan(intent, "peer1", activeKey, records, transaction);
        check(saved.at("phase") == "validated");
        check(transactions == 1 && lastCompares.size() == 4 && lastWrites.size() == 1);
        check(lastCompares.front() == "mod(\"/opcbridge/lab/role/active\") = \"7\"");
        check(lastCompares.back() == "mod(\"/opcbridge/lab/role/replacement\") = \"0\"");
        records[planKey] = {{"value", base64Encode(base64Encode(saved.dump()))}, {"mod_revision", "8"}};
        check(readWorkspacePlan(records[planKey]) == saved);
        check(recordWorkspacePlan(intent, "peer1", activeKey, records, transaction) == saved);
        check(transactions == 1);
        rejected([&] { recordWorkspacePlan(intent, "peer2", activeKey, records, transaction); });
        records[replacementKey] = {{"value", base64Encode(base64Encode(Json{{"phase", "prepared"}}.dump()))}, {"mod_revision", 12}};
        rejected([&] { recordWorkspacePlan(intent, "peer1", activeKey, records, transaction); });
        rejected([&] { commitWorkspacePlan(intent, "peer1", activeKey, records, transaction); });
        check(transactions == 1);
        records.erase(replacementKey);
        records[controlPlanKey] = {{"value", base64Encode(base64Encode(Json{{"phase", "prepared"}}.dump()))}, {"mod_revision", 13}};
        rejected([&] { recordWorkspacePlan(intent, "peer1", activeKey, records, transaction); });
        rejected([&] { commitWorkspacePlan(intent, "peer1", activeKey, records, transaction); });
        records.erase(controlPlanKey);
        auto committed = commitWorkspacePlan(intent, "peer1", activeKey, records, transaction);
        check(committed.at("phase") == "committed");
        check(lastCompares.back() == "mod(\"/opcbridge/lab/role/replacement\") = \"0\"");
        check(lastWrites.size() == 2 && lastWrites.back() == "put " + std::string(requiredKey) + " " + std::string(64, 'c'));
        records[planKey] = {{"value", base64Encode(base64Encode(committed.dump()))}, {"mod_revision", "9"}};
        records.erase(activeKey);
        check(commitWorkspacePlan(intent, "peer2", activeKey, records, transaction) == committed);
        auto changed = intent; changed["candidate_revision"] = std::string(64, 'd');
        rejected([&] { commitWorkspacePlan(changed, "peer1", activeKey, records, transaction); });
        auto applied = completeWorkspacePlan(intent.at("operation_id"), records, transaction);
        check(applied.at("phase") == "applied" && lastCompares.size() == 1);
        rejected([&] { completeWorkspacePlan("another-operation", records, transaction); });
        for (const Json &epoch : {Json(true), Json(0), Json(-1), Json("7"), Json(1.5)}) {
            auto invalid = intent; invalid["authority_revision"] = epoch;
            rejected([&] { workspacePlanPayload(invalid); });
        }
        rejected([&] { base64Decode("!!!!"); });
        rejected([&] { base64Decode("YQ==="); });
        const Transaction conflict = [](const auto &, const auto &) { return false; };
        rejected([&] { completeWorkspacePlan(intent.at("operation_id"), records, conflict); });
        std::cout << checks << " native Workspace plan checks passed\n";
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
