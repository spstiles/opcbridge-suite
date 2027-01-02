#pragma once
#include "control_install.h"
#include "control_scope.h"
namespace opcbridge::redundancy {
using ControlRuntimeCall = std::function<Json(const std::string &, const std::string &)>;
inline ControlInstallHooks controlParticipantHooks(const Json &plan, std::function<Json()> catalog,
    ControlRuntimeCall runtime, std::function<bool(const std::string &, const std::string &, const std::string &)> authorize)
{
    ControlInstallHooks hooks;
    hooks.read = [catalog, plan] { return scopedControlConfiguration(catalog().at("configuration"), plan.value("components", Json::array({"automation", "flow"}))); };
    hooks.validate = [runtime, plan](const Json &configuration) {
        if (configuration != plan.at("candidate")) throw std::runtime_error("The selected control collection changed.");
        if (controlIncludes(plan, "automation")) runtime("automation", "validate");
        if (controlIncludes(plan, "flow")) runtime("flow", "validate");
    };
    hooks.pause = [runtime, plan](const std::string &operation) {
        if (operation != plan.at("operation_id")) throw std::runtime_error("The control installation changed.");
        if (controlIncludes(plan, "flow")) runtime("flow", "pause");
        if (controlIncludes(plan, "automation")) runtime("automation", "pause");
    };
    hooks.fenced = [runtime, plan](const std::string &operation) {
        return operation == plan.at("operation_id") && (!controlIncludes(plan, "flow") || runtime("flow", "status").value("fenced", false)) && (!controlIncludes(plan, "automation") || runtime("automation", "status").value("fenced", false));
    };
    hooks.write = [runtime, plan](const Json &) { if (controlIncludes(plan, "automation")) runtime("automation", "write"); if (controlIncludes(plan, "flow")) runtime("flow", "write"); };
    hooks.reload = [runtime, plan](const Json &) { if (controlIncludes(plan, "automation")) runtime("automation", "reload"); if (controlIncludes(plan, "flow")) runtime("flow", "reload"); };
    hooks.runtimeRevision = [runtime, plan] {
        const auto automation = controlIncludes(plan, "automation") ? runtime("automation", "status") : Json{{"loaded", emptyControlConfiguration().at("automation")}};
        const auto flow = controlIncludes(plan, "flow") ? runtime("flow", "status") : Json{{"loaded", {{"drafts", Json::array()}, {"deployed", Json::array()}}}};
        return controlRevision({{"automation", automation.at("loaded")}, {"drafts", flow.at("loaded").at("drafts")}, {"deployed", flow.at("loaded").at("deployed")}});
    };
    hooks.authorize = authorize;
    hooks.release = [runtime, authorize, plan](const std::string &operation) {
        const auto revision = plan.at("candidate_revision").get<std::string>();
        std::string action;
        if (authorize(operation, revision, "cancel")) action = "cancel";
        else if (authorize(operation, revision, "release")) action = "resume";
        else throw std::runtime_error("The cluster has not authorized control execution release.");
        if (controlIncludes(plan, "automation")) runtime("automation", action);
        if (controlIncludes(plan, "flow")) runtime("flow", action);
    };
    return hooks;
}
} // namespace opcbridge::redundancy
