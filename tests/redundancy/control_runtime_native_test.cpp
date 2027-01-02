#include "../../redundancy/control_runtime_protocol.h"
#include <iostream>
using namespace opcbridge::redundancy;
static int checks = 0;
static void check(bool value) { ++checks; if (!value) throw std::runtime_error("Control runtime protocol check failed: " + std::to_string(checks)); }
template<class Function> static void rejected(Function function) { bool failed = false; try { function(); } catch (const std::exception &) { failed = true; } check(failed); }
int main() {
    try {
        auto candidate = emptyControlConfiguration(); candidate["automation"]["custom"] = "preserved";
        const Json authority{{"member", "peer1"}, {"revision", 7}};
        Json plan{{"operation_id", "12345678-1234-1234-1234-123456789abc"}, {"candidate", candidate}, {"candidate_revision", controlRevision(candidate)}, {"phase", "preparing"}, {"authority", authority}};
        Json request{{"operation_id", plan.at("operation_id")}, {"candidate_revision", plan.at("candidate_revision")}, {"component", "automation"}, {"action", "validate"}, {"member", "peer2"}, {"authority", authority}};
        check(controlRuntimeProof(plan, "peer2", authority, request).at("configuration") == candidate.at("automation"));
        rejected([&] { auto r = request; r["operation_id"] = "another"; controlRuntimeProof(plan, "peer2", authority, r); });
        rejected([&] { auto r = request; r["member"] = "peer1"; controlRuntimeProof(plan, "peer2", authority, r); });
        rejected([&] { auto r = request; r["candidate_revision"] = std::string(64, '0'); controlRuntimeProof(plan, "peer2", authority, r); });
        rejected([&] { auto r = request; r["action"] = "write"; controlRuntimeProof(plan, "peer2", authority, r); });
        rejected([&] { auto r = request; r["action"] = "pause"; controlRuntimeProof(plan, "peer2", authority, r); });
        rejected([&] { auto r = request; r["component"] = "other"; controlRuntimeProof(plan, "peer2", authority, r); });
        rejected([&] { auto p = plan; p["candidate"]["automation"]["custom"] = "changed"; controlRuntimeProof(p, "peer2", authority, request); });
        plan["phase"] = "prepared"; request["action"] = "pause";
        check(controlRuntimeProof(plan, "peer2", authority, request).at("phase") == "prepared");
        auto newAuthority = authority; newAuthority["revision"] = 8;
        rejected([&] { controlRuntimeProof(plan, "peer2", newAuthority, request); });
        request["authority"] = newAuthority;
        rejected([&] { controlRuntimeProof(plan, "peer2", newAuthority, request); });
        plan["phase"] = "committed"; request["action"] = "reload";
        check(controlRuntimeProof(plan, "peer2", newAuthority, request).at("action") == "reload");
        request["component"] = "flow";
        check(controlRuntimeProof(plan, "peer2", newAuthority, request).at("configuration") == Json({{"drafts", Json::array()}, {"deployed", Json::array()}}));
        request["action"] = "resume";
        rejected([&] { controlRuntimeProof(plan, "peer2", newAuthority, request); });
        plan["phase"] = "applied"; check(controlRuntimeProof(plan, "peer2", newAuthority, request).at("action") == "resume");
        plan["phase"] = "cancelling"; request["action"] = "cancel";
        check(controlRuntimeProof(plan, "peer2", newAuthority, request).at("action") == "cancel");
        request["action"] = "write"; rejected([&] { controlRuntimeProof(plan, "peer2", newAuthority, request); });
        request["action"] = "status"; check(controlRuntimeProof(plan, "peer2", newAuthority, request).at("protocol") == 1);
        auto draftPlan = plan; draftPlan["components"] = Json::array({"flow"}); draftPlan["draft_only"] = true;
        check(controlRuntimeProof(draftPlan, "peer2", newAuthority, request).at("draft_only") == true);
        auto regularPlan = plan;
        check(!controlRuntimeProof(regularPlan, "peer2", newAuthority, request).value("draft_only", false));
        auto invalidDraft = draftPlan; invalidDraft["components"] = Json::array({"automation", "flow"});
        rejected([&] { controlRuntimeProof(invalidDraft, "peer2", newAuthority, request); });
        std::cout << checks << " control runtime authorization checks passed\n";
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
