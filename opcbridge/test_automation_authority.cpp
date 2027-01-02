// Exercise the real scheduler and memory-write path, without PLC I/O.
#define main opcbridge_application_main
#include "main.cpp"
#undef main
#include <cassert>

int main() {
    char directory[] = "/tmp/opcbridge-automation-authority-XXXXXX";
    assert(mkdtemp(directory)); const fs::path root(directory);
    const bool guarded = redundancyIo.enabled();
    assert(capture_dispatch_authority().revision == 0);
    {
        RedundancyIoScope queued(RedundancyIoScope::Ticket{123});
        assert(capture_dispatch_authority().revision == 123);
        MqttPublishJob event;
        assert(event.authority.revision == 123);
    }
    assert(capture_dispatch_authority().revision == 0);
    std::ofstream(root / "logic.json") << json{{"scripts", json::array({{
        {"id", "control"}, {"enabled", true}, {"source", "setTag('PLC', 'Output', 42); setTag('_memory', 'Output', 42);"}
    }})}, {"blocks", json::array()}};
    std::vector<DriverContext> drivers(2);
    for (size_t index = 0; index < drivers.size(); ++index) {
        drivers[index].conn.id = index ? "_memory" : "PLC"; drivers[index].conn.driver = "ab_eip";
        TagRuntime target; target.cfg.logical_name = "Output"; target.cfg.datatype = "int32"; target.cfg.writable = true;
        if (index) target.cfg.source_type = "memory";
        drivers[index].tags.push_back(target);
    }
    TagTable table; TagSnapshot initial; initial.connection_id = "_memory"; initial.logical_name = "Output";
    initial.datatype = "int32"; initial.value = int32_t{1}; initial.quality = 1;
    table[make_tag_key("_memory", "Output")] = initial;
    std::mutex driversMutex, uaMutex, mqttMutex; std::deque<UaUpdate> ua; std::deque<MqttPublishJob> mqtt;
    int physicalWrites = 0;
    g_logicAsyncWriteEnqueue = [&](const auto &, const auto &, const auto &, auto *) { ++physicalWrites; return true; };
    automationFeatureScope.configurePath(root / "control-redundancy.json");
    assert(load_logic_config(root.string(), true));
    MqttPublishJob localPublication;
    if (guarded) {
        { RedundancyIoScope local(std::nullopt, std::nullopt, true);
          assert(mqtt_io_authorized()); assert(!plc_io_authorized());
          localPublication = MqttPublishJob{}; assert(localPublication.local_automation); }
        logic_run_validation_cycle({make_tag_key("PLC", "Output"), make_tag_key("_memory", "Output")}, {}, {}, {},
            &drivers, &table, &driversMutex, &ua, &uaMutex, &mqtt, &mqttMutex);
        assert(physicalWrites == 0);
        assert(std::get<int32_t>(table.at(make_tag_key("_memory", "Output")).value) == 42);
        assert(g_logicState.scripts[0].runs_total == 1);
        table.at(make_tag_key("_memory", "Output")).value = int32_t{1};
        g_logicState.scripts[0].runs_total = 0; g_logicState.scripts[0].last_run_ms = 0;
        automationFeatureScope.enable("automation");
        { RedundancyIoScope stale(localPublication.authority, localPublication.execution_generation, localPublication.local_automation);
          assert(!mqtt_io_authorized()); }
    }
    const MqttPublishJob oldPublication;
    controlExecutionGate.pause();
    assert(controlExecutionGate.fenced());
    logic_run_validation_cycle({make_tag_key("PLC", "Output"), make_tag_key("_memory", "Output")}, {}, {}, {},
        &drivers, &table, &driversMutex, &ua, &uaMutex, &mqtt, &mqttMutex);
    assert(physicalWrites == 0 && g_logicState.scripts[0].runs_total == 0);
    std::string pauseError;
    assert(!write_tag_by_name(drivers, "_memory", "Output", "99", table, driversMutex, &pauseError));
    assert(pauseError.find("paused") != std::string::npos);
    controlExecutionGate.resume();
    {
        RedundancyIoScope stalePublication(oldPublication.authority, oldPublication.execution_generation);
        assert(!plc_io_authorized()); // Same role grant, but an obsolete configuration generation.
    }
    assert(capture_execution_generation() != oldPublication.execution_generation);
    logic_run_validation_cycle({make_tag_key("PLC", "Output"), make_tag_key("_memory", "Output")}, {}, {}, {},
        &drivers, &table, &driversMutex, &ua, &uaMutex, &mqtt, &mqttMutex);
    if (guarded) {
        assert(physicalWrites == 0);
        assert(std::get<int32_t>(table.at(make_tag_key("_memory", "Output")).value) == 1);
        assert(g_logicState.scripts[0].runs_total == 0);
        assert(mqtt.empty());
        // Calling the write evaluator directly must not bypass the scheduler gate.
        const auto denied = apply_logic_memory_writes("setTag('_memory', 'Output', 99);", {}, {make_tag_key("_memory", "Output")}, {}, {}, {},
            drivers, table, driversMutex, ua, uaMutex, mqtt, mqttMutex);
        assert(!denied.error.empty());
        g_mqttKnownConnectionIds.insert("MQTT");
        std::string error;
        assert(!write_tag_by_name(drivers, "MQTT", "test/output", "99", table, driversMutex, &error));
        assert(error.find("no confirmed active role") != std::string::npos);
    } else {
        assert(physicalWrites == 1);
        assert(std::get<int32_t>(table.at(make_tag_key("_memory", "Output")).value) == 42);
        assert(g_logicState.scripts[0].runs_total == 1);
    }
    fs::remove_all(root);
    std::cout << (guarded ? "Automation and memory/MQTT outputs remain blocked without confirmed authority\n" : "Standalone automation still executes physical and memory outputs\n");
}
