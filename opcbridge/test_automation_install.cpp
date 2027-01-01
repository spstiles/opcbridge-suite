// Actual Automation loader, scheduler, memory write path and durable installer.
#define main opcbridge_application_main
#include "main.cpp"
#undef main

static int checks = 0;
static void check(bool value) { ++checks; if (!value) throw std::runtime_error("Automation install check failed: " + std::to_string(checks)); }
template<class Function> static void rejected(Function function) { bool failed = false; try { function(); } catch (const std::exception &) { failed = true; } check(failed); }

int main() {
    char directory[] = "/tmp/opcbridge-automation-install-XXXXXX";
    if (!mkdtemp(directory)) return 1;
    const fs::path root(directory);
    try {
        check(!redundancyIo.enabled()); // This fixture must not borrow an installed active-role grant.
        constexpr auto operation = "12345678-1234-1234-1234-123456789abc";
        constexpr auto another = "22345678-1234-1234-1234-123456789abc";
        auto definition = [](int value) {
            return json{{"version", 2}, {"custom_setting", "preserved"}, {"scripts", json::array()},
                {"blocks", json::array({{{"id", "control"}, {"enabled", true}, {"setup_source", "let retained = " + std::to_string(value) + ";"},
                    {"loop_source", "setTag('_memory', 'Output', retained);"}}})}};
        };
        const auto original = definition(7);
        auto candidate = definition(9);
        candidate["scripts"].push_back({{"id", "disabled-work"}, {"enabled", false}, {"source", "unfinished ("}});
        opcbridge::redundancy::writeJson(root / "logic.json", original);
        const std::set<std::string> keys{make_tag_key("_memory", "Output")};
        const auto validator = [&](const json &value) { validate_automation_install_configuration(value, keys, keys, {}); };
        auto runtime = make_automation_install_runtime(root.string(), validator);
        runtime->restore(); check(load_logic_config(root.string(), true));
        std::vector<DriverContext> drivers(1); drivers[0].conn.id = "_memory"; drivers[0].conn.driver = "memory";
        TagRuntime target; target.cfg.logical_name = "Output"; target.cfg.datatype = "int32";
        target.cfg.source_type = "memory"; target.cfg.writable = true; drivers[0].tags.push_back(target);
        TagTable table; TagSnapshot initial; initial.connection_id = "_memory"; initial.logical_name = "Output";
        initial.datatype = "int32"; initial.value = int32_t{0}; initial.quality = 1; table[make_tag_key("_memory", "Output")] = initial;
        std::mutex driverMutex, uaMutex, mqttMutex; std::deque<UaUpdate> ua; std::deque<MqttPublishJob> mqtt;
        const auto cycle = [&] { logic_run_validation_cycle(keys, {}, {}, {}, &drivers, &table, &driverMutex, &ua, &uaMutex, &mqtt, &mqttMutex); };
        const auto value = [&] { return std::get<int32_t>(table.at(make_tag_key("_memory", "Output")).value); };
        cycle(); check(value() == 7);
        const MqttPublishJob oldEvent;
        rejected([&] { runtime->write(operation, candidate); });
        fs::create_directory(root / ".automation-control-pause.json");
        rejected([&] { runtime->pause(operation); });
        check(runtime->fenced());
        fs::remove(root / ".automation-control-pause.json");
        runtime->pause(operation); check(runtime->fenced());
        struct stat info{}; check(stat((root / ".automation-control-pause.json").c_str(), &info) == 0 && (info.st_mode & 0777) == 0600);
        const auto previousRevision = g_logicState.revision;
        cycle(); check(value() == 7 && g_logicState.revision == previousRevision);
        check(!load_logic_config(root.string(), true)); // Forced ordinary reload must not bypass the pause.
        runtime->write(operation, original);
        runtime->reload(operation, original);
        check(g_logicState.revision == previousRevision);
        check(g_logicState.scripts[0].setup_initialized && !g_logicState.scripts[0].retained_vars.empty());
        runtime->write(operation, candidate);
        check(runtime->saved() == candidate && g_logicLoadedConfiguration == original);
        check(!load_logic_config(root.string(), false));
        rejected([&] { runtime->resume(operation); });
        runtime->reload(operation, candidate);
        check(value() == 7 && g_logicLoadedConfiguration == candidate);
        for (const auto &script : g_logicState.scripts) check(!script.setup_initialized && script.retained_vars.empty() && script.last_run_ms == 0);
        rejected([&] { runtime->resume(another); });
        rejected([&] { runtime->pause(another); });
        // Simulate process-local runtime state being lost, while retaining files.
        runtime.reset();
        { std::lock_guard<std::mutex> lock(g_logicMutex); g_logicState = LogicRuntimeState{}; g_logicLoadedConfiguration = nullptr; }
        runtime = make_automation_install_runtime(root.string(), validator); runtime->restore();
        check(runtime->fenced()); cycle(); check(value() == 7);
        check(load_logic_config(root.string(), true, true)); // Startup inspection while execution remains paused.
        runtime->resume(operation); check(!controlExecutionGate.paused());
        { RedundancyIoScope stale(oldEvent.authority, oldEvent.execution_generation);
          std::string error; check(!write_tag_by_name(drivers, "_memory", "Output", "99", table, driverMutex, &error)); }
        cycle(); check(value() == 9); // Setup runs only after release, under the selected definition.
        runtime->pause(another);
        auto invalid = candidate; invalid["blocks"][0]["loop_source"] = "setTag('_memory','Missing',1);";
        rejected([&] { runtime->write(another, invalid); });
        invalid = candidate; invalid["blocks"][0]["setup_source"] = "let retained = tag('Missing','Input');";
        rejected([&] { runtime->validate(invalid); });
        invalid = candidate; invalid["blocks"][0]["loop_source"] = "setTag('_system','Anything',1);";
        rejected([&] { runtime->validate(invalid); });
        invalid = candidate; invalid["blocks"][0]["setup_source"] = "unfinished (";
        rejected([&] { runtime->validate(invalid); });
        invalid = candidate; invalid["blocks"][0]["id"] = "disabled-work";
        rejected([&] { runtime->validate(invalid); });
        check(runtime->saved() == candidate && g_logicLoadedConfiguration == candidate);
        auto mqttDefinition = candidate; mqttDefinition["blocks"][0]["loop_source"] = "setTag('MQTT','topic/output',1);";
        validate_automation_install_configuration(mqttDefinition, keys, keys, {}, {"MQTT"}); // Validate without publishing.
        check(value() == 9);
        json flowConfiguration{{"drafts", json::array()}, {"deployed", json::array({{{"name", "Control Flow"}, {"enabled", true},
            {"nodes", json::array({{{"type", "opc_tag_write"}, {"config", {{"connection_id", "_memory"}, {"tag_name", "Output"}}}}})}}})}};
        validate_flow_install_references(flowConfiguration, keys, keys, {}, {});
        rejected([&] { validate_flow_install_references(flowConfiguration, keys, {}, {}, {}); });
        auto missingFlow = flowConfiguration; missingFlow["deployed"][0]["nodes"][0]["config"]["tag_name"] = "Missing";
        rejected([&] { validate_flow_install_references(missingFlow, keys, keys, {}, {}); });
        auto mqttFlow = flowConfiguration; mqttFlow["deployed"][0]["nodes"][0] = {{"type", "mqtt_publish"}, {"config", {{"connection_id", "MQTT"}, {"topic", "test"}}}};
        rejected([&] { validate_flow_install_references(mqttFlow, keys, keys, {}, {}); });
        validate_flow_install_references(mqttFlow, keys, keys, {}, {"MQTT"});
        missingFlow["deployed"][0]["enabled"] = false; validate_flow_install_references(missingFlow, keys, keys, {}, {});
        missingFlow["deployed"] = json::array(); missingFlow["drafts"] = flowConfiguration.at("deployed");
        validate_flow_install_references(missingFlow, {}, {}, {}, {}); // Draft references are not promoted into running control.
        fs::rename(root / "logic.json", root / "saved.json"); fs::create_directory(root / "logic.json");
        rejected([&] { runtime->write(another, candidate); });
        check(runtime->fenced() && g_logicLoadedConfiguration == candidate);
        fs::remove(root / "logic.json"); fs::rename(root / "saved.json", root / "logic.json");
        runtime->resume(another);
        // A malformed legacy collection that the loader skips is not a valid
        // runtime proof, even if the loader preserves its historical behavior.
        runtime->pause(operation);
        auto duplicate = candidate; duplicate["blocks"].push_back(duplicate["blocks"][0]);
        opcbridge::redundancy::writeJson(root / "logic.json", duplicate);
        check(load_logic_config(root.string(), true, true)); check(g_logicLoadedConfiguration.is_null());
        rejected([&] { runtime->resume(operation); });
        runtime->write(operation, candidate); runtime->reload(operation, candidate); runtime->resume(operation);
        runtime.reset();
        std::ofstream(root / ".automation-control-pause.json") << "invalid recovery data";
        runtime = make_automation_install_runtime(root.string(), validator);
        rejected([&] { runtime->restore(); }); check(controlExecutionGate.fenced());
        runtime.reset(); controlExecutionGate.resume();
        fs::remove_all(root);
        std::cout << checks << " actual Automation install/restart/validation checks passed\n";
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; fs::remove_all(root); return 1; }
}
