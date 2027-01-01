#pragma once
#include "control_install.h"
namespace opcbridge::redundancy {
using ControlRuntimeCall = std::function<Json(const std::string &, const std::string &)>;
inline ControlInstallHooks controlParticipantHooks(const Json &plan, std::function<Json()> catalog,
    ControlRuntimeCall runtime, std::function<bool(const std::string &, const std::string &, const std::string &)> authorize)
{
    ControlInstallHooks hooks;
    hooks.read = [catalog] { return catalog().at("configuration"); };
    hooks.validate = [runtime, plan](const Json &configuration) {
        if (configuration != plan.at("candidate")) throw std::runtime_error("The selected control collection changed.");
        runtime("automation", "validate"); runtime("flow", "validate");
    };
    hooks.pause = [runtime, plan](const std::string &operation) {
        if (operation != plan.at("operation_id")) throw std::runtime_error("The control installation changed.");
        runtime("flow", "pause"); runtime("automation", "pause");
    };
    hooks.fenced = [runtime, plan](const std::string &operation) {
        return operation == plan.at("operation_id") && runtime("flow", "status").value("fenced", false) && runtime("automation", "status").value("fenced", false);
    };
    hooks.write = [runtime](const Json &) { runtime("automation", "write"); runtime("flow", "write"); };
    hooks.reload = [runtime](const Json &) { runtime("automation", "reload"); runtime("flow", "reload"); };
    hooks.runtimeRevision = [runtime] {
        const auto automation = runtime("automation", "status"), flow = runtime("flow", "status");
        return controlRevision({{"automation", automation.at("loaded")}, {"drafts", flow.at("loaded").at("drafts")}, {"deployed", flow.at("loaded").at("deployed")}});
    };
    hooks.authorize = authorize;
    hooks.release = [runtime, authorize, plan](const std::string &operation) {
        const auto revision = plan.at("candidate_revision").get<std::string>();
        std::string action;
        if (authorize(operation, revision, "cancel")) action = "cancel";
        else if (authorize(operation, revision, "release")) action = "resume";
        else throw std::runtime_error("The cluster has not authorized control execution release.");
        runtime("automation", action); runtime("flow", action);
    };
    return hooks;
}
} // namespace opcbridge::redundancy
