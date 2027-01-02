#define main opcbridge_flow_application_main
#include "../../opcbridge-flow/opcbridge_flow.cpp"
#undef main
#include <cassert>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#include <future>

static void require(bool condition, const std::string &message) { if (!condition) throw std::runtime_error(message); }
template<class F> static void wait_for(F ready, const std::string &message) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready()) { if (std::chrono::steady_clock::now() >= until) throw std::runtime_error(message); std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
}
static json flow(const std::string &id, json nodes, json edges) {
    return {{"id", id}, {"name", id}, {"enabled", true}, {"mode", "active"}, {"nodes", nodes}, {"edges", edges}};
}
static json node(const std::string &id, const std::string &type, json config = json::object()) { return {{"id", id}, {"type", type}, {"config", config}}; }
struct HttpFixture {
    httplib::Server server; std::thread thread; int port;
    HttpFixture() : port(server.bind_to_any_port("127.0.0.1")) {}
    void start() { require(port > 0, "Could not bind test API"); thread = std::thread([&] { server.listen_after_bind(); }); }
    ~HttpFixture() { server.stop(); if (thread.joinable()) thread.join(); }
};
struct Broker {
    pid_t pid = -1;
    Broker(const char *binary, const fs::path &root, int &port) {
        if (!binary) return;
        const int socketFd = socket(AF_INET, SOCK_STREAM, 0);
        require(socketFd >= 0, "Could not choose a broker port");
        sockaddr_in local{}; local.sin_family = AF_INET; local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(bind(socketFd, reinterpret_cast<sockaddr *>(&local), sizeof(local)) == 0, "Could not reserve a broker port");
        socklen_t length = sizeof(local); require(getsockname(socketFd, reinterpret_cast<sockaddr *>(&local), &length) == 0, "Could not read broker port");
        port = ntohs(local.sin_port); close(socketFd);
        const auto config = root / "broker.conf";
        std::ofstream(config) << "listener " << port << " 127.0.0.1\nallow_anonymous true\npersistence false\nlog_type error\n";
        pid = fork(); require(pid >= 0, "Could not start test broker");
        if (!pid) { execl(binary, binary, "-c", config.c_str(), static_cast<char *>(nullptr)); _exit(127); }
    }
    ~Broker() { if (pid > 0) { kill(pid, SIGTERM); waitpid(pid, nullptr, 0); } }
};
struct MqttObserver {
    std::atomic<bool> subscribed{false}; std::atomic<int> messages{0};
    mosquitto *client = nullptr;
    explicit MqttObserver(int port) {
        client = mosquitto_new("authority-test-observer", true, this);
        require(client, "Could not create MQTT observer");
        mosquitto_connect_callback_set(client, [](mosquitto *c, void *, int rc) { if (!rc) mosquitto_subscribe(c, nullptr, "test/#", 0); });
        mosquitto_subscribe_callback_set(client, [](mosquitto *, void *p, int, int, const int *) { static_cast<MqttObserver *>(p)->subscribed = true; });
        mosquitto_message_callback_set(client, [](mosquitto *, void *p, const mosquitto_message *) { ++static_cast<MqttObserver *>(p)->messages; });
        if (mosquitto_connect(client, "127.0.0.1", port, 20) != MOSQ_ERR_SUCCESS || mosquitto_loop_start(client) != MOSQ_ERR_SUCCESS) {
            mosquitto_destroy(client); client = nullptr; throw std::runtime_error("MQTT observer connect failed");
        }
    }
    ~MqttObserver() { if (client) { mosquitto_disconnect(client); mosquitto_loop_stop(client, true); mosquitto_destroy(client); } }
};
int main(int argc, char **argv) {
    fs::path root;
    try {
        root = fs::temp_directory_path() / ("opcbridge-flow-authority-" + std::to_string(getpid()));
        fs::create_directories(root / "connections");
        // A restart restores originals before an uncommitted two-file Save,
        // or finishes both collections after its durable commit decision.
        const json original{{"drafts",json::array()},{"deployed",json::array()}};
        const json next{{"drafts",json::array({{{"id","saved"}}})},{"deployed",json::array({{{"id","saved"}}})}};
        for (const auto *phase : {"preparing","committed"}) {
            opcbridge::redundancy::writeJson(root/"save-recovery.json",{{"version",1},{"phase",phase},{"original",original},{"next",next}});
            FlowSaveStore(root/"recovery-drafts.json",root/"recovery-deployed.json",root/"save-recovery.json").recover();
            const auto &expected=std::string(phase)=="committed" ? next : original;
            require(opcbridge::redundancy::readJson(root/"recovery-drafts.json").at("flows")==expected.at("drafts"),"Draft recovery mismatch");
            require(opcbridge::redundancy::readJson(root/"recovery-deployed.json").at("flows")==expected.at("deployed"),"Runtime recovery mismatch");
            require(!fs::exists(root/"save-recovery.json"),"Recovery journal was not cleared");
        }
        mosquitto_lib_init();
        int brokerPort = 0; Broker broker(argc > 1 ? argv[1] : nullptr, root, brokerPort);
        if (brokerPort) {
            std::ofstream(root / "connections/mqtt.json") << json{{"id", "mqtt"}, {"driver", "mqtt"}, {"settings", {{"host", "127.0.0.1"}, {"port", brokerPort}}}};
        }
        std::atomic<std::uint64_t> clock{1}; RedundancyIoAuthority authority;
        auto admit = [&] { return authority.admit(clock.load()); };
        auto allowed = [&](ExecutionTicket ticket) { return authority.canDispatch(ticket, clock.load()); };
        std::atomic<int> writes{0}, emails{0}; std::atomic<bool> switchInWrite{false}, switchInEmail{false};
        std::atomic<bool> holdWrite{false}, writeHeld{false};
        HttpFixture api;
        api.server.Post("/write", [&](const auto &, auto &response) {
            ++writes;
            if (holdWrite.load()) {
                writeHeld = true;
                const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
                while (holdWrite.load() && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (switchInWrite.exchange(false)) { authority.revoke(12); require(authority.confirm(13, 20000, clock.load()), "Could not switch write grant"); }
            response.set_content("{\"ok\":true}", "application/json");
        });
        api.server.Post("/alarm/api/email/send", [&](const auto &, auto &response) {
            ++emails;
            if (switchInEmail.exchange(false)) { authority.revoke(13); require(authority.confirm(14, 20000, clock.load()), "Could not switch email grant"); }
            response.set_content("{\"ok\":true}", "application/json");
        }); api.start();
        ServiceConfig config; config.opcbridge_base_url = config.alarms_base_url = "http://127.0.0.1:" + std::to_string(api.port);
        config.connections_dir = (root / "connections").string();
        {
            FlowService local(config, (root / "local-drafts.json").string(), (root / "local-deployed.json").string(), (root / "local-state.json").string(), "", "");
            local.start();
            const auto graph = flow("local", {node("input", "manual_input"), node("debug", "debug")}, {{{"from", "input"}, {"to", "debug"}}});
            auto newFlow=graph;newFlow.erase("enabled");newFlow.erase("mode");
            require(local.save_flow(newFlow).value("ok", false), "One-step Flow Save failed");
            require(local.configuration().at("deployed")[0].at("enabled")==true && local.configuration().at("deployed")[0].at("mode")=="active", "New Flow defaults suppress outputs");
            require(local.configuration().at("deployed").size()==1, "Save did not apply the Flow");
            require(local.inject("local", "input", 9).value("ok", false), "An unconfigured local Flow was role gated");
            wait_for([&] { return local.flows().at("runtime").at("local").at("nodes").at("debug").value("status", "") == "ok"; }, "Local Flow did not run");
            const auto savedConfiguration=local.configuration();
            auto broken=graph; broken["edges"][0]["to"]="missing";
            require(!local.save_flow(broken).value("ok",true), "Invalid Flow Save succeeded");
            require(local.configuration()==savedConfiguration, "Invalid Save replaced the working graph");
            // A failed second-file write must keep the running graph intact.
            fs::rename(root/"local-deployed.json",root/"local-deployed.backup");
            fs::create_directory(root/"local-deployed.json");
            auto renamed=graph; renamed["name"]="Should not apply";
            require(!local.save_flow(renamed).value("ok",true), "Blocked Save succeeded");
            require(local.flows().at("drafts")[0]["name"]=="local", "Blocked Save changed the editor graph");
            fs::remove(root/"local-deployed.json");fs::rename(root/"local-deployed.backup",root/"local-deployed.json");
            FlowSaveStore(root/"local-drafts.json",root/"local-deployed.json",root/"local-state.json.save.json").recover();
            require(local.configuration()==savedConfiguration, "Failed Save did not recover originals");
            auto other=graph;other["id"]="other";other["name"]="Other";
            require(local.save_flow(other).value("ok",false), "Second Flow Save failed");
            require(local.flows().at("runtime").at("local").at("nodes").at("debug").at("status")=="ok", "Saving another Flow discarded runtime state");
            other["enabled"]=false;require(local.save_flow(other).value("ok",false), "Disabled Save failed");
            require(!local.inject("other","input",1).value("ok",true), "Disabled Flow accepted input");
            require(local.delete_flow("other").value("ok",false), "Flow Delete failed");
            require(local.configuration().at("deployed").size()==1, "Delete left a running Flow");
            if (executionAuthorityFile.enabled()) {
                local.pause_execution(); local.enable_redundancy(); local.resume_execution();
                require(!local.inject("local", "input", 10).value("ok", true), "Configured Flow ignored missing active authority");
            }
            local.stop();
            fs::remove(root / "control-redundancy.json");
        }
        {
            auto legacy=flow("legacy",{node("input","manual_input"),node("debug","debug")},{{{"from","input"},{"to","debug"}}});legacy["mode"]="monitor";
            opcbridge::redundancy::writeJson(root/"legacy-drafts.json",{{"flows",json::array({legacy})}});
            opcbridge::redundancy::writeJson(root/"legacy-live.json",{{"flows",json::array({legacy})}});
            FlowService previous(config,(root/"legacy-drafts.json").string(),(root/"legacy-live.json").string(),(root/"legacy-state.json").string(),"","");
            previous.start();
            require(previous.loaded_configuration().at("deployed")[0].at("mode")=="monitor","Startup silently activated legacy outputs");
            require(previous.save_flow(legacy).value("ok",false),"Explicit Save of legacy Flow failed");
            require(previous.loaded_configuration().at("deployed")[0].at("mode")=="active","Explicit Save did not activate legacy Flow");
            previous.stop();
        }
        {
            FlowService service(config, (root / "drafts.json").string(), (root / "deployed.json").string(), (root / "state.json").string(), "write-token", "email-token", admit, allowed);
            service.start();
            const auto deploy = [&](const json &value) {
                const auto saved = service.save_flow(value); require(saved.value("ok", false), saved.dump());
            };
            const auto input = node("input", "manual_input");
            const auto output = node("output", "opc_tag_write", {{"connection_id", "PLC"}, {"tag_name", "Output"}});
            deploy(flow("direct", {input, output}, {{{"from", "input"}, {"to", "output"}}}));
            deploy(flow("delay", {input, node("delay", "delay", {{"delay_ms", 400}}), output}, {{{"from", "input"}, {"to", "delay"}}, {{"from", "delay"}, {"to", "output"}}}));
            deploy(flow("fanout", {input, output, node("second", "opc_tag_write", {{"connection_id", "PLC"}, {"tag_name", "Second"}})}, {{{"from", "input"}, {"to", "output"}}, {{"from", "input"}, {"to", "second"}}}));
            deploy(flow("email", {input, node("email", "email_output", {{"to", "one@example.invalid,two@example.invalid"}})}, {{{"from", "input"}, {"to", "email"}}}));
            if (brokerPort) deploy(flow("mqtt", {input, node("mqtt", "mqtt_publish", {{"connection_id", "mqtt"}, {"topic", "test/output"}})}, {{{"from", "input"}, {"to", "mqtt"}}}));
            require(!service.inject("direct", "input", 1).value("ok", true), "Standby accepted an injection");
            require(!service.health().at("execution").at("authorized").get<bool>(), "Standby reported execution authorized");
            require(service.health().at("mqtt").at("connected") == 0, "Standby connected to MQTT");
            require(writes == 0 && emails == 0, "Standby sent an output");
            const auto beforeEdit = service.configuration();
            require(!beforeEdit.contains("runtime"), "Configuration export leaked runtime state");
            auto draftEdit = flow("direct", {input, output}, {{{"from", "input"}, {"to", "output"}}});
            draftEdit["name"] = "Unpublished draft";
            require(service.save_draft(draftEdit).value("ok", false), "Draft edit did not save");
            const auto afterEdit = service.configuration();
            bool draftFound = false, deployedUnchanged = false;
            for (const auto &definition : afterEdit.at("drafts")) if (definition.at("id") == "direct") draftFound = definition.at("name") == "Unpublished draft";
            for (const auto &definition : afterEdit.at("deployed")) if (definition.at("id") == "direct") deployedUnchanged = definition.at("name") != "Unpublished draft";
            require(draftFound && deployedUnchanged && beforeEdit.at("deployed") == afterEdit.at("deployed"), "Saving a draft changed the deployed export");
            const auto listedBeforeFailure = service.flows().at("drafts");
            fs::create_directory(root / "drafts.json.tmp"); // Deterministic save failure, including when tests run as root.
            draftEdit["name"] = "This must not be saved";
            require(!service.save_draft(draftEdit).value("ok", true), "Blocked save unexpectedly succeeded");
            require(service.configuration() == afterEdit && service.flows().at("drafts") == listedBeforeFailure, "Failed save changed the exported or in-memory draft");
            auto temporaryDraft = flow("temporary-draft", {input}, json::array());
            fs::remove(root / "drafts.json.tmp");
            require(service.save_draft(temporaryDraft).value("ok", false), "Temporary draft did not save");
            fs::create_directory(root / "drafts.json.tmp");
            require(!service.remove_draft("temporary-draft").value("ok", true), "Blocked deletion unexpectedly succeeded");
            bool retainedDraft = false;
            const auto afterFailedDeletion = service.flows();
            for (const auto &definition : afterFailedDeletion.at("drafts")) if (definition.at("id") == "temporary-draft") retainedDraft = true;
            require(retainedDraft, "Failed deletion removed the in-memory draft");
            fs::remove(root / "drafts.json.tmp");
            require(service.remove_draft("temporary-draft").value("ok", false), "Draft deletion failed after storage recovery");
            // A read failure is not an empty configuration. Nor should a failed
            // disk save expose an unsaved in-memory draft to reconciliation.
            const auto savedDraftText = [&] { std::ifstream inputFile(root / "drafts.json"); return std::string(std::istreambuf_iterator<char>(inputFile), {}); }();
            std::ofstream(root / "drafts.json") << "invalid JSON";
            bool malformedRejected = false;
            try { service.configuration(); } catch (const std::exception &) { malformedRejected = true; }
            require(malformedRejected, "Malformed saved Flow configuration was treated as empty");
            std::ofstream(root / "drafts.json") << savedDraftText;
            require(authority.confirm(10, 10000, clock.load()), "Could not grant authority");
            if (brokerPort) wait_for([&] { return service.health().at("mqtt").at("connected") == 1; }, "Active flow did not connect to MQTT");
            require(service.inject("direct", "input", 42).value("ok", false), "Active injection rejected");
            wait_for([&] { return writes == 1; }, "Active output missing");
            require(service.inject("delay", "input", 99).value("ok", false), "Delayed injection rejected");
            wait_for([&] { return service.flows().at("runtime").at("delay").at("nodes").at("delay").value("status", "").find("delaying") != std::string::npos; }, "Delay was not queued");
            authority.revoke(10); require(authority.confirm(11, 10000, clock.load()), "Could not replace authority");
            std::this_thread::sleep_for(std::chrono::milliseconds(650));
            require(writes == 1, "Old delayed event used a newer grant");
            require(service.inject("direct", "input", 55).value("ok", false), "New authority rejected");
            wait_for([&] { return writes == 2; }, "New authority did not write");
            clock = 10000;
            require(!service.inject("direct", "input", 66).value("ok", true), "Expired grant accepted an injection");
            if (brokerPort) wait_for([&] { return service.health().at("mqtt").at("connected") == 0; }, "Expired flow kept its MQTT connection");
            require(authority.confirm(12, 20000, clock.load()), "Could not restore authority");
            switchInWrite = true;
            require(service.inject("fanout", "input", 1).value("ok", false), "Fanout rejected");
            wait_for([&] { return writes == 3; }, "First fanout output missing");
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            require(writes == 3, "Second fanout output reacquired authority");
            switchInEmail = true;
            require(service.inject("email", "input", 1).value("ok", false), "Email injection rejected");
            wait_for([&] { return emails == 1; }, "First email missing");
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            require(emails == 1, "Second email recipient used a newer grant");
            if (brokerPort) {
                MqttObserver observer(brokerPort);
                wait_for([&] { return observer.subscribed.load(); }, "MQTT observer did not subscribe");
                wait_for([&] { return service.health().at("mqtt").at("connected") == 1; }, "Flow MQTT did not recover");
                require(service.inject("mqtt", "input", "active").value("ok", false), "Active MQTT injection rejected");
                wait_for([&] { return observer.messages == 1; }, "Active MQTT message missing");
                authority.revoke(14);
                require(!service.inject("mqtt", "input", "standby").value("ok", true), "Standby MQTT injection accepted");
                std::this_thread::sleep_for(std::chrono::milliseconds(200)); require(observer.messages == 1, "Standby published MQTT");
            }
            service.stop();
        }
        // Exercise the actual authenticated local component RPC binding.
        {
            FlowService controlled(config, (root / "rpc-drafts.json").string(), (root / "rpc-deployed.json").string(), (root / "rpc-state.json").string(), "", "",
                [] { return std::optional<ExecutionTicket>{ExecutionTicket{0}}; }, [](ExecutionTicket ticket) { return ticket.revision == 0; });
            controlled.start(); HttpFixture controlApi;
            bind_flow_control_runtime(controlApi.server, controlled, "local-service-token"); controlApi.start();
            httplib::Client client("127.0.0.1", controlApi.port);
            json proof{{"protocol", 1}, {"component", "flow"}, {"operation_id", "12345678-1234-1234-1234-123456789abc"},
                {"phase", "preparing"}, {"action", "validate"}, {"configuration", {{"drafts", json::array()}, {"deployed", json::array()}}}};
            auto call = [&](const std::string &token) { return client.Post("/control-runtime", {{"X-OPCBridge-Control-Token", token}}, proof.dump(), "application/json"); };
            auto response = call("wrong"); require(response && response->status == 403, "Unauthenticated Flow control request was accepted");
            response = call("local-service-token"); require(response && response->status == 200, "Flow validation RPC failed");
            proof["action"] = "pause"; response = call("local-service-token"); require(response && response->status == 409, "Flow paused before the prepared phase");
            proof["phase"] = "prepared"; response = call("local-service-token"); require(response && response->status == 200 && controlled.execution_fenced(), "Flow pause RPC did not fence execution");
            proof["phase"] = "committed"; proof["action"] = "write"; response = call("local-service-token"); require(response && response->status == 200, "Flow installation RPC failed");
            proof["action"] = "reload"; response = call("local-service-token"); require(response && response->status == 200, "Flow reload RPC failed");
            proof["action"] = "resume"; response = call("local-service-token"); require(response && response->status == 409, "Flow resumed before cluster application");
            proof["phase"] = "applied"; response = call("local-service-token"); require(response && response->status == 200 && !controlled.execution_fenced(), "Flow release RPC failed");
            proof["phase"] = "cancelling"; proof["action"] = "cancel"; response = call("local-service-token"); require(response && response->status == 200, "An unpaused preparation could not be cancelled");
            controlled.stop();
        }
        // A service without redundancy continues running normally.
        {
            FlowService standalone(config, (root / "standalone-drafts.json").string(), (root / "standalone-deployed.json").string(), (root / "standalone-state.json").string(), "", "",
                [] { return std::optional<ExecutionTicket>{ExecutionTicket{0}}; }, [](ExecutionTicket ticket) { return ticket.revision == 0; });
            standalone.start();
            auto value = flow("standalone", {node("input", "manual_input"), node("output", "opc_tag_write", {{"connection_id", "PLC"}, {"tag_name", "Output"}})}, {{{"from", "input"}, {"to", "output"}}});
            require(standalone.save_draft(value).value("ok", false) && standalone.deploy("standalone").value("ok", false), "Standalone deployment failed");
            const int before = writes.load(); require(standalone.inject("standalone", "input", 1).value("ok", false), "Standalone injection failed");
            wait_for([&] { return writes == before + 1; }, "Standalone output missing");
            const auto drainGraph = flow("drain", {node("input", "manual_input"), node("first", "opc_tag_write", {{"connection_id", "PLC"}, {"tag_name", "First"}}),
                node("second", "opc_tag_write", {{"connection_id", "PLC"}, {"tag_name", "Second"}})},
                {{{"from", "input"}, {"to", "first"}}, {{"from", "input"}, {"to", "second"}}});
            require(standalone.save_draft(drainGraph).value("ok", false) && standalone.deploy("drain").value("ok", false), "Drain test graph failed");
            const int beforeDrain = writes.load(); holdWrite = true;
            require(standalone.inject("drain", "input", 1).value("ok", false), "Drain test injection failed");
            wait_for([&] { return writeHeld.load(); }, "Write did not enter the HTTP dispatch");
            auto pause = std::async(std::launch::async, [&] { standalone.pause_execution(); });
            wait_for([&] { return standalone.health().at("execution").at("paused").get<bool>(); }, "Flow pause was not requested");
            const bool stillDraining = pause.wait_for(std::chrono::milliseconds(30)) == std::future_status::timeout;
            holdWrite = false;
            require(stillDraining, "Flow claimed a pause before an in-flight dispatch finished");
            require(pause.wait_for(std::chrono::seconds(5)) == std::future_status::ready, "Flow pause did not drain"); pause.get();
            require(standalone.execution_fenced() && writes == beforeDrain + 1, "Paused fanout emitted another write");
            require(!standalone.inject("standalone", "input", 2).value("ok", true), "Paused Flow accepted input");
            if (brokerPort) require(standalone.health().at("mqtt").at("connected") == 0, "Paused Flow kept MQTT connected");
            standalone.resume_execution();
            require(standalone.inject("standalone", "input", 3).value("ok", false), "Resumed Flow rejected input");
            wait_for([&] { return writes == beforeDrain + 2; }, "Resumed Flow did not write");
            const auto delayed = flow("pause-delay", {node("input", "manual_input"), node("delay", "delay", {{"delay_ms", 400}}),
                node("output", "opc_tag_write", {{"connection_id", "PLC"}, {"tag_name", "Output"}})}, {{{"from", "input"}, {"to", "delay"}}, {{"from", "delay"}, {"to", "output"}}});
            require(standalone.save_draft(delayed).value("ok", false) && standalone.deploy("pause-delay").value("ok", false), "Pause-delay graph failed");
            require(standalone.inject("pause-delay", "input", 4).value("ok", false), "Pause-delay injection failed");
            wait_for([&] { return standalone.flows().at("runtime").at("pause-delay").at("nodes").at("delay").value("status", "").find("delaying") != std::string::npos; }, "Pause-delay was not queued");
            standalone.pause_execution(); standalone.resume_execution();
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
            require(writes == beforeDrain + 2, "A delayed event survived the configuration pause");
            const auto unfinished=flow("unfinished", {node("input", "opc_tag_input", {{"connection_id",""},{"tag_name",""}})}, json::array());
            require(standalone.save_draft(unfinished).value("ok",false), "An unfinished draft could not be saved");
            require(!standalone.deploy("unfinished").value("ok",true), "An unfinished draft was deployed");
            standalone.pause_execution();
            const auto runtimeBeforeDraft = standalone.flows().at("runtime");
            auto draftOnly = standalone.loaded_configuration();
            draftOnly["drafts"][0]["name"] = "Editor-only change";
            standalone.write_install_configuration(draftOnly);
            standalone.reload_install_configuration(draftOnly);
            require(standalone.loaded_configuration().at("drafts")[0].at("name") == "Editor-only change", "Draft-only install did not update the draft");
            require(standalone.flows().at("runtime") == runtimeBeforeDraft, "Draft-only install reset running Flow state");
            standalone.reload_install_configuration(draftOnly);
            require(standalone.flows().at("runtime") == runtimeBeforeDraft, "Repeated unchanged install reset running Flow state");
            standalone.resume_execution();
            auto replacement = standalone.loaded_configuration();
            json deployedReplacement;
            for (const auto &item : replacement.at("deployed")) if (item.at("id") == "standalone") deployedReplacement = item;
            deployedReplacement["name"] = "Installed deployment";
            replacement["deployed"] = json::array({deployedReplacement});
            for (auto &item : replacement["drafts"]) if (item.at("id") == "standalone") item["name"] = "Future draft";
            bool unpausedRejected = false;
            try { standalone.write_install_configuration(replacement); } catch (const std::exception &) { unpausedRejected = true; }
            require(unpausedRejected, "Live Flow definitions were installed without a pause");
            standalone.pause_execution();
            require(!standalone.save_draft(value).value("ok", true) && !standalone.deploy("standalone").value("ok", true) &&
                !standalone.disable("standalone").value("ok", true) && !standalone.remove_draft("pause-delay").value("ok", true), "Ordinary editing bypassed the installation pause");
            standalone.validate_install_configuration(replacement);
            auto invalid = replacement; invalid["deployed"][0]["edges"][0]["to"] = "missing-node";
            bool invalidRejected = false;
            try { standalone.validate_install_configuration(invalid); } catch (const std::exception &) { invalidRejected = true; }
            require(invalidRejected, "An invalid graph passed installation validation");
            auto badMetadata = replacement; badMetadata["deployed"][0]["deployed_ms"] = "not a timestamp";
            bool metadataRejected = false;
            try { standalone.validate_install_configuration(badMetadata); } catch (const std::exception &) { metadataRejected = true; }
            require(metadataRejected, "Invalid runtime metadata passed installation validation");
            standalone.write_install_configuration(replacement);
            bool prematureResumeRejected = false;
            try { standalone.resume_execution(); } catch (const std::exception &) { prematureResumeRejected = true; }
            require(prematureResumeRejected && standalone.execution_fenced(), "Saved but unloaded definitions were allowed to execute");
            standalone.reload_install_configuration(replacement);
            require(standalone.loaded_configuration().at("deployed")[0].at("name") == "Installed deployment", "Runtime did not load the selected deployment");
            require(writes == beforeDrain + 2 && !standalone.inject("standalone", "input", 5).value("ok", true), "Reload emitted an event or released the pause");
            bool wrongOperationRejected = false;
            try { standalone.resume_execution("another-operation"); } catch (const std::exception &) { wrongOperationRejected = true; }
            require(wrongOperationRejected, "Another operation released the Flow pause");
            standalone.stop();
            FlowService restarted(config, (root / "standalone-drafts.json").string(), (root / "standalone-deployed.json").string(), (root / "standalone-state.json").string(), "", "",
                [] { return std::optional<ExecutionTicket>{ExecutionTicket{0}}; }, [](ExecutionTicket ticket) { return ticket.revision == 0; });
            restarted.start();
            require(restarted.execution_fenced() && !restarted.inject("standalone", "input", 6).value("ok", true), "Flow reboot lost the installation pause");
            require(restarted.loaded_configuration().at("deployed")[0].at("name") == "Installed deployment", "Reboot loaded the wrong definitions");
            restarted.resume_execution();
            require(restarted.inject("standalone", "input", 7).value("ok", false), "Recovered Flow did not resume");
            wait_for([&] { return writes == beforeDrain + 3; }, "Recovered Flow did not dispatch");
            const auto pauseFile = root / "standalone-state.json.control-pause.json";
            fs::rename(pauseFile, root / "previous-pause.json"); fs::create_directory(pauseFile);
            bool pauseWriteRejected = false;
            try { restarted.pause_execution("new-operation"); } catch (const std::exception &) { pauseWriteRejected = true; }
            require(pauseWriteRejected && restarted.execution_fenced(), "Pause storage failure did not stop Flow execution");
            fs::remove(pauseFile); fs::rename(root / "previous-pause.json", pauseFile);
            restarted.pause_execution("new-operation"); restarted.resume_execution("new-operation");
            restarted.stop();
            std::ofstream(root / "standalone-state.json.control-pause.json") << "invalid pause state";
            FlowService corrupt(config, (root / "standalone-drafts.json").string(), (root / "standalone-deployed.json").string(), (root / "standalone-state.json").string(), "", "");
            bool corruptRejected = false;
            try { corrupt.start(); } catch (const std::exception &) { corruptRejected = true; }
            require(corruptRejected && corrupt.execution_fenced(), "Corrupt pause state started Flow execution");
        }
        fs::remove_all(root);
        std::cout << "Flow standby, dispatch fencing, expiry, delayed events, fanout, email, " << (brokerPort ? "real MQTT, " : "") << "configuration installation/pause/reboot, and standalone checks passed\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; if (!root.empty()) fs::remove_all(root); return 1; }
}
