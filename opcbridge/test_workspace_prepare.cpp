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
