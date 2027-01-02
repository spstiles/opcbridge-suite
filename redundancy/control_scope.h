#pragma once
#include "control_config.h"
namespace opcbridge::redundancy {
inline Json controlComponents(const Json &value = Json::array({"automation", "flow"})) {
    if (!value.is_array() || value.empty()) throw std::invalid_argument("Choose Flow or Automation setup.");
    std::set<std::string> selected;
    for (const auto &entry : value) {
        if (!entry.is_string()) throw std::invalid_argument("Invalid control component selection.");
        const auto name = entry.get<std::string>();
        if ((name != "automation" && name != "flow") || !selected.insert(name).second)
            throw std::invalid_argument("Invalid or duplicate control component selection.");
    }
    Json result = Json::array(); for (const auto &name : selected) result.push_back(name); return result;
}
inline bool controlIncludes(const Json &plan, const std::string &component) {
    const auto components = controlComponents(plan.value("components", Json::array({"automation", "flow"})));
    return std::find(components.begin(), components.end(), component) != components.end();
}
inline Json scopedControlConfiguration(const Json &configuration, const Json &components) {
    auto result = normalizeControlConfiguration(configuration);
    const Json scope{{"components", controlComponents(components)}};
    if (!controlIncludes(scope, "automation")) result["automation"] = emptyControlConfiguration().at("automation");
    if (!controlIncludes(scope, "flow")) { result["drafts"] = Json::array(); result["deployed"] = Json::array(); }
    return result;
}
inline Json scopedControlCatalog(const Json &catalog, const Json &components) {
    return controlCatalog(scopedControlConfiguration(catalog.at("configuration"), components));
}
} // namespace opcbridge::redundancy
