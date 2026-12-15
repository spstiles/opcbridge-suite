#include "workspace_prepare.h"

#include <cassert>

int main() {
    using json = nlohmann::json;
    RuntimeConfigState::Snapshot saved;
    saved.files["connections/a.json"] = json{{"id", "a"}};
    saved.files["connections/b.json"] = json{{"id", "b"}};
    saved.files["tags/a.json"] = json{{"connection_id", "a"}, {"tags", json::array()}};

    const auto candidate = prepare_workspace_candidate(saved,
        json{{"connections/a.json", json{{"id", "a"}, {"gateway", "192.0.2.10"}}}},
        json::array({"tags/a.json"}));
    assert(!candidate.files.count("tags/a.json"));
    assert(candidate.files.at("connections/b.json") == saved.files.at("connections/b.json"));
    assert(!saved.files.at("connections/a.json").contains("gateway"));
    assert(saved.files.count("tags/a.json"));

    saved.files["tags/legacy.jsonc"] = saved.files.at("tags/a.json");
    saved.files["tags/unrelated.json"] = json{{"connection_id", "b"}, {"tags", json::array()}};
    saved.files["tags/orphan.json"] = json{{"connection_id", "orphan"}, {"tags", json::array()}};
    const auto deleted = prepare_workspace_candidate(saved, json::object(), json::array({"connections/a.json"}));
    assert(!deleted.files.count("tags/a.json"));
    assert(!deleted.files.count("tags/legacy.jsonc"));
    assert(deleted.files.at("tags/unrelated.json") == saved.files.at("tags/unrelated.json"));
    assert(deleted.files.at("tags/orphan.json") == saved.files.at("tags/orphan.json"));

    const auto moved = prepare_workspace_candidate(saved,
        json{{"connections/renamed.json", saved.files.at("connections/a.json")}},
        json::array({"connections/a.json"}));
    assert(moved.files.count("tags/a.json"));
    assert(moved.files.count("tags/legacy.jsonc"));

    auto rejects = [&](const json &writes, const json &deletions) {
        try { prepare_workspace_candidate(saved, writes, deletions); }
        catch (const std::invalid_argument &) { return true; }
        return false;
    };
    assert(rejects(json{{"connections/../logic.json", json::object()}}, json::array()));
    assert(rejects(json{{"connections/a.json", json::object()}}, json::array({"connections/a.json"})));
    assert(rejects(json::object(), json::array({"connections/missing.json"})));
    assert(rejects(json::object(), json::array({"tags/a.json", "tags/a.json"})));
}
