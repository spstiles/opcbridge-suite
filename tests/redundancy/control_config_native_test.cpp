#include "../../redundancy/control_config.h"
#include <iostream>
using namespace opcbridge::redundancy;
static int checks = 0;
static void check(bool value) { ++checks; if (!value) throw std::runtime_error("Control collection check failed: " + std::to_string(checks)); }
template<class Function> static void rejected(Function function)
{ bool failed = false; try { function(); } catch (const std::exception &) { failed = true; } check(failed); }
static Json source(const std::string &peer, const std::string &id) { return {{"peer", peer}, {"id", id}}; }
static Json graph(const std::string &id, const std::string &name, int value)
{
    return {{"id", id}, {"name", name}, {"enabled", true}, {"mode", "active"},
        {"nodes", Json::array({{{"id", "input"}, {"type", "manual_input"}, {"config", {{"value", value}}}}})}, {"edges", Json::array()}};
}
int main()
{
    try {
        auto first = emptyControlConfiguration(), second = first;
        first["automation"]["scripts"] = Json::array({{{"id", "script-a"}, {"name", "Total"}, {"enabled", true}, {"source", "setTag('PLC','Total',1);"}}});
        second["automation"]["blocks"] = Json::array({{{"id", "block-b"}, {"name", "Cycle"}, {"setup_source", "var n=0;"}, {"loop_source", "n++;"}}});
        second["automation"]["custom_setting"] = {{"preserve", true}};
        first["drafts"] = Json::array({graph("flow-a", "Pump", 2)});
        first["deployed"] = Json::array({graph("flow-a", "Pump", 1)});
        first["deployed"][0]["deployed_ms"] = 123;
        second["drafts"] = Json::array({graph("flow-b", "Pump", 3)});
        second["deployed"] = Json::array({graph("flow-b", "Pump", 1)});
        second["deployed"][0]["deployed_ms"] = 456;
        auto catalogs = controlCatalogPair(first, second);
        check(catalogs["peer1"]["items"]["deployed"][0]["content_revision"] == catalogs["peer2"]["items"]["deployed"][0]["content_revision"]);
        check(catalogs["peer1"]["items"]["drafts"][0]["content_revision"] != catalogs["peer2"]["items"]["drafts"][0]["content_revision"]);
        check(catalogs["peer1"]["revision"] != catalogs["peer2"]["revision"]);
        Json proposal{{"expected_revisions", {{"peer1", catalogs["peer1"]["revision"]}, {"peer2", catalogs["peer2"]["revision"]}}},
            {"automation_settings_peer", "peer2"},
            {"scripts", Json::array({{{"target_id", "total"}, {"source", source("peer1", "script-a")}}})},
            {"blocks", Json::array({{{"target_id", "cycle"}, {"source", source("peer2", "block-b")}}})},
            {"flows", Json::array({{{"target_id", "pump"}, {"draft", source("peer2", "flow-b")}, {"deployed", source("peer1", "flow-a")}}})}};
        const auto prepared = prepareControlCollection(catalogs, proposal), result = prepared.at("configuration");
        check(result["automation"]["custom_setting"]["preserve"] == true);
        check(result["automation"]["scripts"][0]["source"] == first["automation"]["scripts"][0]["source"]);
        check(result["automation"]["blocks"][0]["setup_source"] == "var n=0;");
        check(result["drafts"][0]["id"] == "pump" && result["deployed"][0]["id"] == "pump");
        check(result["drafts"][0]["nodes"][0]["config"]["value"] == 3);
        check(result["deployed"][0]["nodes"][0]["config"]["value"] == 1);
        check(result["deployed"][0]["deployed_ms"] == 123);
        check(prepared.at("revision") == controlRevision(result));
        check(prepareControlCollection(catalogs, proposal) == prepared);
        auto draftOnly = proposal; draftOnly["flows"][0]["deployed"] = nullptr;
        check(prepareControlCollection(catalogs, draftOnly)["configuration"]["deployed"].empty());
        auto deployedOnly = proposal; deployedOnly["flows"][0]["draft"] = nullptr;
        check(prepareControlCollection(catalogs, deployedOnly)["configuration"]["drafts"].empty());
        auto empty = proposal; empty["scripts"] = Json::array(); empty["blocks"] = Json::array(); empty["flows"] = Json::array();
        check(prepareControlCollection(catalogs, empty)["configuration"]["deployed"].empty());
        // A genuinely empty catalog is valid; an unavailable/malformed source
        // must never be converted into an empty catalog and erase configuration.
        check(controlCatalog(emptyControlConfiguration()).at("revision").is_string());
        rejected([&] { controlCatalog(Json::object()); });
        rejected([&] { auto p = proposal; p["flows"][0].erase("deployed"); prepareControlCollection(catalogs, p); });
        rejected([&] { auto p = proposal; p["flows"][0]["deployed"] = source("peer1", "missing"); prepareControlCollection(catalogs, p); });
        rejected([&] { auto p = proposal; p["scripts"][0]["source"]["peer"] = "witness"; prepareControlCollection(catalogs, p); });
        rejected([&] { auto p = proposal; p["blocks"][0]["target_id"] = "total"; prepareControlCollection(catalogs, p); });
        rejected([&] { auto p = proposal; p["scripts"].push_back(p["scripts"][0]); p["scripts"][1]["target_id"] = "duplicate"; prepareControlCollection(catalogs, p); });
        rejected([&] { auto p = proposal; p["flows"][0]["target_id"] = "bad/id"; prepareControlCollection(catalogs, p); });
        rejected([&] { auto p = proposal; p["flows"][0]["deployed"] = nullptr;
            p["flows"].push_back({{"target_id", "pump"}, {"draft", nullptr}, {"deployed", source("peer1", "flow-a")}}); prepareControlCollection(catalogs, p); });
        rejected([&] { auto p = proposal; p["flows"][0]["draft"] = nullptr; p["flows"][0]["deployed"] = nullptr; prepareControlCollection(catalogs, p); });
        rejected([&] { auto p = proposal; p["expected_revisions"]["peer1"] = std::string(64, 'a'); prepareControlCollection(catalogs, p); });
        rejected([&] { auto c = catalogs; c["peer1"]["configuration"]["automation"]["scripts"][0]["enabled"] = false; prepareControlCollection(c, proposal); });
        rejected([&] { auto p = proposal; p["expected_revisions"]["peer3"] = "extra"; prepareControlCollection(catalogs, p); });
        rejected([&] { auto d = first; d["drafts"].push_back(d["drafts"][0]); controlCatalog(d); });
        rejected([&] { auto d = first; d["automation"]["blocks"] = second["automation"]["blocks"]; d["automation"]["blocks"][0]["id"] = "script-a"; controlCatalog(d); });
        rejected([&] { auto d = first; d["automation"]["scripts"][0]["source"] = 123; controlCatalog(d); });
        // Different array order cannot create a false discrepancy.
        auto ordered = first; ordered["drafts"].push_back(graph("another", "Another", 9));
        auto reversed = ordered; std::reverse(reversed["drafts"].begin(), reversed["drafts"].end());
        check(controlRevision(ordered) == controlRevision(reversed));
        // Even presentation/unknown properties are preserved and revisioned.
        reversed["drafts"][0]["nodes"][0]["x"] = 120;
        check(controlRevision(ordered) != controlRevision(reversed));
        auto scriptOrder = first;
        scriptOrder["automation"]["scripts"].push_back({{"id", "second"}, {"name", "Total"}, {"source", "setTag('PLC','Total',2);"}});
        auto reversedScripts = scriptOrder;
        std::reverse(reversedScripts["automation"]["scripts"].begin(), reversedScripts["automation"]["scripts"].end());
        check(controlRevision(scriptOrder) != controlRevision(reversedScripts));
        check(normalizeControlConfiguration(reversedScripts)["automation"]["scripts"][0]["id"] == "second");
        check(first["drafts"][0]["id"] == "flow-a" && second["drafts"][0]["id"] == "flow-b");
        std::cout << checks << " native control configuration checks passed\n";
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
