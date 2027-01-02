#pragma once
#include "control_scope.h"
#include "../opcbridge/automation_dependencies.h"

namespace opcbridge::redundancy {
// Each choice belongs to one selected version and node. Equal-looking IDs on
// different source servers never imply a shared replacement decision.
inline Json prepareMappedControlCollection(const Json &catalogs, Json proposal)
{
    const auto components = controlComponents(proposal.value("components", Json::array({"automation", "flow"})));
    proposal.erase("components");
    const auto mappings = proposal.value("flow_connection_mappings", Json::array());
    proposal.erase("flow_connection_mappings");
    proposal.erase("code_reference_reviews");
    Json scoped = Json::object();
    for (const auto *peer : {"peer1", "peer2"}) scoped[peer] = scopedControlCatalog(catalogs.at(peer), components);
    auto prepared = prepareControlCollection(scoped, proposal);
    prepared["components"] = components;
    if (!mappings.is_array()) throw std::invalid_argument("Flow connection choices must be a list.");
    std::set<std::string> used;
    for (const auto &mapping : mappings) {
        if (!mapping.is_object() || mapping.size() != 4) throw std::invalid_argument("Invalid Flow connection choice.");
        const auto section = mapping.at("section").get<std::string>();
        const auto itemId = controlId(mapping.at("item_id")), nodeId = controlId(mapping.at("node_id"));
        const auto connection = controlId(mapping.at("connection_id"));
        if (section != "drafts" && section != "deployed") throw std::invalid_argument("Connection choices apply only to Flow versions.");
        if (!used.insert(Json::array({section, itemId, nodeId}).dump()).second) throw std::invalid_argument("Duplicate Flow connection choice.");
        bool found = false;
        for (auto &flow : prepared["configuration"][section]) if (flow.at("id") == itemId)
            for (auto &node : flow["nodes"]) if (node.value("id", "") == nodeId) {
                const auto type = node.value("type", "");
                if (type != "opc_tag_input" && type != "opc_tag_write" && type != "mqtt_subscribe" && type != "mqtt_publish")
                    throw std::invalid_argument("This Flow node does not use a connection.");
                if (!node.contains("config") || !node["config"].is_object()) throw std::invalid_argument("Invalid Flow node configuration.");
                node["config"]["connection_id"] = connection; found = true;
            }
        if (!found) throw std::invalid_argument("The Flow version or node no longer exists. Review again.");
    }
    prepared["configuration"] = normalizeControlConfiguration(prepared.at("configuration"));
    prepared["revision"] = controlRevision(prepared.at("configuration"));
    return prepared;
}

inline Json controlReferenceReport(const Json &configuration, const Json &workspace, bool checkDrafts = true, bool checkDeployed = true)
{
    const auto normalized = normalizeControlConfiguration(configuration);
    if (!workspace.at("connections").is_array() || !workspace.at("tags").is_array())
        throw std::invalid_argument("A complete Workspace is required for reference validation.");
    std::map<std::string, Json> connections;
    std::map<std::string, std::vector<std::string>> names;
    for (const auto &connection : workspace.at("connections")) {
        const auto id = connection.at("id").get<std::string>();
        if (!connections.emplace(id, connection).second) throw std::invalid_argument("Duplicate Workspace connection identity.");
        const auto name = connection.value("name", "");
        if (!name.empty()) names[name].push_back(id);
    }
    std::set<std::pair<std::string, std::string>> tags;
    for (const auto &tag : workspace.at("tags")) tags.emplace(tag.at("connection_id").get<std::string>(), tag.at("name").get<std::string>());
    auto automationSettings = normalized.at("automation"); automationSettings.erase("scripts"); automationSettings.erase("blocks");
    Json issues = Json::array();
    auto inspect = [&](const std::string &section, const Json &item, const std::string &location,
                       const std::string &connection, const std::string &tag, bool mqtt, bool write) {
        std::string id = connection, problem;
        const bool flowReference = section == "drafts" || section == "deployed";
        // Built-in system inputs are checked against actual runtime system tags
        // by the core before deployment, not against saved connection files.
        if (flowReference && connection == "_system") {
            if (!write && !tag.empty()) return;
            problem = write ? "system_tags_read_only" : "missing_tag";
        }
        if (connection == "_system" && (section == "scripts" || section == "blocks")) problem = "runtime_reference_review";
        if (problem.empty() && connection != "_memory" && !connections.count(id)) {
            const auto found = names.find(connection);
            if (found != names.end() && found->second.size() == 1) id = found->second.front();
            else problem = found == names.end() ? "missing_connection" : "ambiguous_connection";
        }
        if (problem.empty() && mqtt && (!connections.count(id) || connections.at(id).value("driver", "") != "mqtt")) problem = "wrong_connection_type";
        const bool mqttDestination = write && connections.count(id) && connections.at(id).value("driver", "") == "mqtt" && !tag.empty();
        if (problem.empty() && !mqtt && !mqttDestination && !tags.count({id, tag})) problem = "missing_tag";
        if (!problem.empty()) issues.push_back({{"section", section}, {"item_id", item.at("id")},
            {"name", item.value("name", "Unnamed")}, {"location", location}, {"connection", connection}, {"tag", tag}, {"problem", problem}});
    };
    for (const auto *section : {"drafts", "deployed"}) for (const auto &flow : normalized.at(section)) for (const auto &node : flow.at("nodes")) {
        if (std::string(section) == "deployed" && !flow.value("enabled", true)) continue;
        if ((std::string(section) == "drafts" && !checkDrafts) || (std::string(section) == "deployed" && !checkDeployed)) continue;
        const auto type = node.value("type", "");
        const bool mqtt = type == "mqtt_subscribe" || type == "mqtt_publish";
        if (!mqtt && type != "opc_tag_input" && type != "opc_tag_write") continue;
        const auto config = node.value("config", Json::object());
        inspect(section, flow, node.value("id", ""), config.value("connection_id", ""), config.value("tag_name", ""), mqtt, type == "opc_tag_write");
    }
    for (const auto *section : {"scripts", "blocks"}) for (const auto &item : normalized.at("automation").at(section)) {
        const std::vector<std::string> fields = std::string(section) == "scripts" ? std::vector<std::string>{"source"} : std::vector<std::string>{"setup_source", "loop_source"};
        for (const auto &field : fields) {
            const auto issueStart = issues.size();
            const auto dependencies = automation_read_dependencies(item.at(field).get<std::string>());
            for (const auto &[connection, tag] : dependencies.references) inspect(section, item, field, connection, tag, false, dependencies.writes.count({connection, tag}) != 0);
            if (!dependencies.complete) issues.push_back({{"section", section}, {"item_id", item.at("id")},
                {"name", item.value("name", "Unnamed")}, {"location", field}, {"problem", "manual_code_review"}, {"reason", dependencies.reason}});
            for (auto index = issueStart; index < issues.size(); ++index) issues[index]["source_revision"] = sha256(Json{{"source", item.at(field)}, {"settings", automationSettings}}.dump());
        }
    }
    const auto workspaceRevision = sha256(Json{{"connections", workspace.at("connections")}, {"tags", workspace.at("tags")}}.dump());
    for (auto &issue : issues) issue["workspace_revision"] = workspaceRevision;
    return {{"issues", issues}, {"complete", issues.empty()}};
}
// Acknowledgement is only for code that static checking cannot prove. It
// never removes a known missing/ambiguous literal reference or wrong type.
inline Json reviewedControlReferenceReport(const Json &configuration, const Json &workspace, const Json &reviews, bool checkDrafts = true, bool checkDeployed = true)
{
    auto report = controlReferenceReport(configuration, workspace, checkDrafts, checkDeployed);
    if (!reviews.is_array()) throw std::invalid_argument("Code reference reviews must be a list.");
    std::set<std::string> accepted;
    Json acknowledged = Json::array();
    auto identity = [](const Json &value) {
        return Json::array({value.at("section"), value.at("item_id"), value.at("location"), value.at("source_revision"), value.at("workspace_revision")}).dump();
    };
    auto reviewable = [](const Json &issue) {
        return issue.at("problem") == "manual_code_review" || issue.at("problem") == "runtime_reference_review";
    };
    for (const auto &review : reviews) {
        if (!review.is_object() || review.size() != 5) throw std::invalid_argument("Invalid code reference review.");
        const auto key = identity(review);
        if (!accepted.insert(key).second) throw std::invalid_argument("Duplicate code reference review.");
        bool found = false;
        for (const auto &issue : report.at("issues")) if (reviewable(issue) && identity(issue) == key) {
            found = true;
            acknowledged.push_back(issue);
        }
        if (!found) throw std::invalid_argument("The reviewed code changed or no longer needs review. Review the selected version again.");
    }
    Json unresolved = Json::array();
    for (const auto &issue : report.at("issues"))
        if (!reviewable(issue) || !accepted.count(identity(issue))) unresolved.push_back(issue);
    report["issues"] = unresolved; report["complete"] = unresolved.empty(); report["reviewed_code"] = acknowledged;
    return report;
}
} // namespace opcbridge::redundancy
