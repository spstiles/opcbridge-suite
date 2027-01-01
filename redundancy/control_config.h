#pragma once
#include "native_common.h"
#include <map>
#include <set>

namespace opcbridge::redundancy {
// Configuration only. Runtime values, queues and credentials do not belong in
// these documents. Draft and deployed graphs deliberately remain independent.
inline Json emptyControlConfiguration()
{
    return {{"automation", {{"version", 2}, {"scripts", Json::array()}, {"blocks", Json::array()}}},
            {"drafts", Json::array()}, {"deployed", Json::array()}};
}
inline std::string controlId(const Json &value)
{
    if (!value.is_string()) throw std::invalid_argument("A configuration item needs an ID.");
    const auto id = value.get<std::string>();
    if (id.empty() || id.size() > 256 || id.find_first_of("\r\n\t") != std::string::npos)
        throw std::invalid_argument("Invalid configuration item ID.");
    return id;
}
inline const Json &controlItems(const Json &document, const std::string &section)
{
    if (section == "scripts" || section == "blocks") return document.at("automation").at(section);
    if (section == "drafts" || section == "deployed") return document.at(section);
    throw std::invalid_argument("Unknown control configuration section.");
}
inline Json &controlItems(Json &document, const std::string &section)
{
    if (section == "scripts" || section == "blocks") return document.at("automation").at(section);
    if (section == "drafts" || section == "deployed") return document.at(section);
    throw std::invalid_argument("Unknown control configuration section.");
}
inline Json normalizeControlConfiguration(Json document)
{
    if (!document.is_object() || document.size() != 3 || !document.at("automation").is_object())
        throw std::invalid_argument("An Automation configuration and both Flow collections are required.");
    if (document.dump().size() > 16 * 1024 * 1024) throw std::invalid_argument("Control configuration is too large.");
    std::set<std::string> automationIds;
    for (const std::string section : {"scripts", "blocks", "drafts", "deployed"}) {
        auto &items = controlItems(document, section);
        if (!items.is_array() || items.size() > 20000) throw std::invalid_argument("Invalid control configuration collection.");
        std::map<std::string, Json> indexed;
        for (const auto &item : items) {
            if (!item.is_object()) throw std::invalid_argument("Every control configuration item must be an object.");
            const auto id = controlId(item.at("id"));
            if (!indexed.emplace(id, item).second) throw std::invalid_argument("Duplicate control configuration ID.");
            if (section == "scripts" || section == "blocks") {
                if (!automationIds.insert(id).second) throw std::invalid_argument("Scripts and blocks must have distinct IDs.");
                for (const std::string &key : section == "scripts" ? std::vector<std::string>{"source"} : std::vector<std::string>{"setup_source", "loop_source"})
                    if (!item.at(key).is_string()) throw std::invalid_argument("Automation source must be text.");
            } else {
                if (!std::regex_match(id, std::regex("[A-Za-z0-9_-]+")) || !item.at("name").is_string() || item.at("name").get<std::string>().empty() ||
                    !item.at("nodes").is_array() || !item.at("edges").is_array())
                    throw std::invalid_argument("Invalid Flow definition.");
            }
        }
        // Flow loads collections into ID-keyed maps. Automation executes its
        // arrays in order, so sorting scripts/blocks could change control logic.
        if (section == "drafts" || section == "deployed") {
            items = Json::array();
            for (const auto &[id, item] : indexed) items.push_back(item);
        }
    }
    return document;
}
inline std::string controlRevision(const Json &document)
{ return sha256(normalizeControlConfiguration(document).dump()); }

inline Json controlCatalog(const Json &document)
{
    const auto normalized = normalizeControlConfiguration(document);
    Json result{{"revision", sha256(normalized.dump())}, {"configuration", normalized}, {"items", Json::object()}};
    for (const std::string section : {"scripts", "blocks", "drafts", "deployed"}) {
        auto &entries = result["items"][section] = Json::array();
        for (const auto &item : controlItems(normalized, section)) {
            auto content = item; content.erase("id");
            if (section == "deployed") content.erase("deployed_ms");
            entries.push_back({{"id", item.at("id")}, {"name", item.value("name", item.at("id").get<std::string>())},
                {"revision", sha256(item.dump())}, {"content_revision", sha256(content.dump())}});
        }
    }
    return result;
}
inline Json controlCatalogPair(const Json &first, const Json &second)
{ return {{"peer1", controlCatalog(first)}, {"peer2", controlCatalog(second)}}; }

// A name is a display hint, never an implicit identity/overwrite decision.
// Every selected item names its peer and source ID; the result has an explicit
// target ID. Reusing a source twice is rejected rather than duplicating control.
inline Json prepareControlCollection(const Json &catalogs, const Json &proposal)
{
    if (!catalogs.is_object() || catalogs.size() != 2 || !proposal.is_object() || proposal.size() != 5)
        throw std::invalid_argument("Both source catalogs and an explicit final collection are required.");
    Json sources = Json::object(), expected = proposal.at("expected_revisions");
    if (!expected.is_object() || expected.size() != 2) throw std::invalid_argument("Both source revisions are required.");
    for (const std::string peer : {"peer1", "peer2"}) {
        sources[peer] = normalizeControlConfiguration(catalogs.at(peer).at("configuration"));
        const auto revision = sha256(sources.at(peer).dump());
        if (catalogs.at(peer).at("revision") != revision || expected.at(peer) != revision)
            throw std::invalid_argument("Control configuration changed after preview. Reopen setup.");
    }
    const auto settingsPeer = proposal.at("automation_settings_peer").get<std::string>();
    if (!sources.contains(settingsPeer)) throw std::invalid_argument("Choose the Automation settings source.");
    auto result = emptyControlConfiguration();
    result["automation"] = sources.at(settingsPeer).at("automation");
    result["automation"]["scripts"] = Json::array(); result["automation"]["blocks"] = Json::array();
    std::set<std::string> used;
    auto select = [&](const Json &choice, const std::string &section, const std::string &target) {
        if (!choice.is_object() || choice.size() != 2) throw std::invalid_argument("Choose a source server and item.");
        const auto peer = choice.at("peer").get<std::string>(), id = controlId(choice.at("id"));
        if (!sources.contains(peer)) throw std::invalid_argument("Invalid control configuration source.");
        if (!used.insert(Json::array({peer, section, id}).dump()).second) throw std::invalid_argument("A control item was selected more than once.");
        for (const auto &item : controlItems(sources.at(peer), section)) if (item.at("id") == id) {
            auto selected = item; selected["id"] = target;
            controlItems(result, section).push_back(std::move(selected)); return;
        }
        throw std::invalid_argument("The selected control item no longer exists.");
    };
    for (const std::string section : {"scripts", "blocks"}) {
        const auto &choices = proposal.at(section);
        if (!choices.is_array()) throw std::invalid_argument("The final Automation collection must be a list.");
        for (const auto &choice : choices) {
            if (!choice.is_object() || choice.size() != 2) throw std::invalid_argument("Invalid Automation selection.");
            select(choice.at("source"), section, controlId(choice.at("target_id")));
        }
    }
    if (!proposal.at("flows").is_array()) throw std::invalid_argument("The final Flow collection must be a list.");
    std::set<std::string> flowTargets;
    for (const auto &choice : proposal.at("flows")) {
        if (!choice.is_object() || choice.size() != 3) throw std::invalid_argument("Choose the draft and deployed version separately.");
        const auto target = controlId(choice.at("target_id"));
        if (!flowTargets.insert(target).second) throw std::invalid_argument("Two Flows cannot use the same final ID.");
        if (choice.at("draft").is_null() && choice.at("deployed").is_null()) throw std::invalid_argument("An empty Flow selection must be removed from the final list.");
        if (!choice.at("draft").is_null()) select(choice.at("draft"), "drafts", target);
        if (!choice.at("deployed").is_null()) select(choice.at("deployed"), "deployed", target);
    }
    // Also catches cross-kind Automation collisions and two flows assigned the
    // same target ID. Keep editor-only drafts without creating running graphs.
    result = normalizeControlConfiguration(std::move(result));
    return {{"configuration", result}, {"revision", sha256(result.dump())}, {"expected_revisions", expected}};
}
} // namespace opcbridge::redundancy
