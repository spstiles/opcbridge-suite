#pragma once
#include "control_references.h"
namespace opcbridge::redundancy {
// Build one editor operation against an already reconciled pair. No live
// runtime state belongs here; the existing durable coordinator installs it.
inline Json prepareControlEdit(const Json &catalogs, const Json &change, std::int64_t timestamp)
{
    if (!change.is_object()) throw std::invalid_argument("A control edit is required.");
    const std::set<std::string> allowed{"expected_revisions", "component", "action", "id", "definition", "code_reference_reviews"};
    for (const auto &[key, value] : change.items()) {
        (void)value;
        if (!allowed.count(key)) throw std::invalid_argument("Unknown control edit field.");
    }
    const auto components = controlComponents(Json::array({change.at("component")}));
    const auto expected = change.at("expected_revisions");
    if (!expected.is_object() || expected.size() != 2) throw std::invalid_argument("Both control revisions are required.");
    Json configuration;
    for (const auto *peer : {"peer1", "peer2"}) {
        const auto current = scopedControlConfiguration(catalogs.at(peer).at("configuration"), components);
        const auto revision = controlRevision(current);
        if (catalogs.at(peer).at("revision") != revision || expected.at(peer) != revision)
            throw std::invalid_argument("Control definitions changed while editing. Reload before saving.");
        if (configuration.is_null()) configuration = current;
        else if (configuration != current) throw std::invalid_argument("Merge Flows and Automation on both servers before editing the shared configuration.");
    }
    const auto component = change.at("component").get<std::string>(), action = change.at("action").get<std::string>();
    if (component == "automation") {
        if (action != "save" || change.contains("id")) throw std::invalid_argument("Unsupported Automation edit.");
        configuration["automation"] = change.at("definition");
    } else if (component == "flow") {
        if (action == "save_draft" || action == "save") {
            auto definition = change.at("definition");
            if (action == "save") {
                if (timestamp <= 0) throw std::invalid_argument("A save timestamp is required.");
                definition["mode"] = "active";
                if (!definition.contains("enabled")) definition["enabled"] = true;
            }
            const auto id = controlId(definition.at("id"));
            if (change.contains("id") && change.at("id") != id) throw std::invalid_argument("The saved Flow identity changed.");
            auto &drafts = configuration["drafts"];
            bool replaced = false;
            for (auto &draft : drafts) if (draft.at("id") == id) { draft = definition; replaced = true; break; }
            if (!replaced) drafts.push_back(definition);
            if (action == "save") {
                auto live = definition; live["deployed_ms"] = timestamp;
                auto &deployed = configuration["deployed"];
                bool updated = false;
                for (auto &flow : deployed) if (flow.at("id") == id) { flow = live; updated = true; break; }
                if (!updated) deployed.push_back(live);
            }
        } else {
            if (change.contains("definition")) throw std::invalid_argument("Only saving a draft accepts a Flow definition.");
            const auto id = controlId(change.at("id"));
            const auto find = [&](const char *section) -> Json {
                for (const auto &item : configuration.at(section)) if (item.at("id") == id) return item;
                return nullptr;
            };
            const auto erase = [&](const char *section) {
                auto &items = configuration[section];
                for (auto it = items.begin(); it != items.end(); ++it) if (it->at("id") == id) { items.erase(it); return; }
            };
            if (action == "deploy") {
                auto draft = find("drafts");
                if (draft.is_null()) throw std::invalid_argument("Save the Flow draft before deploying it.");
                if (timestamp <= 0) throw std::invalid_argument("A deployment timestamp is required.");
                draft["deployed_ms"] = timestamp; erase("deployed"); configuration["deployed"].push_back(draft);
            } else if (action == "disable") {
                if (find("deployed").is_null()) throw std::invalid_argument("The Flow is not deployed.");
                erase("deployed");
            } else if (action == "delete") {
                if (find("drafts").is_null() && find("deployed").is_null()) throw std::invalid_argument("The Flow no longer exists.");
                erase("deployed"); erase("drafts");
            } else throw std::invalid_argument("Unsupported Flow edit.");
        }
    } else throw std::invalid_argument("Unknown control component.");
    configuration = normalizeControlConfiguration(std::move(configuration));
    return {{"configuration", configuration}, {"revision", controlRevision(configuration)}, {"expected_revisions", expected}, {"components", components}, {"draft_only", component == "flow" && action == "save_draft"}};
}
} // namespace opcbridge::redundancy
