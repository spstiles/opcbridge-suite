#include "../../redundancy/control_apply.h"
#include <iostream>
using namespace opcbridge::redundancy;
static int checks = 0;
static void check(bool value) { ++checks; if (!value) throw std::runtime_error("Control install check failed: " + std::to_string(checks)); }
template<class Function> static void rejected(Function function) { bool failed = false; try { function(); } catch (const std::exception &) { failed = true; } check(failed); }
constexpr auto operation = "12345678-1234-1234-1234-123456789abc";
constexpr auto another = "22345678-1234-1234-1234-123456789abc";

struct Replica {
    fs::path root;
    std::string runtime, paused;
    bool failWrite = false, failReload = false, wrongRuntime = false, failRelease = false, dropFenceOnWrite = false, failPause = false;
    int writes = 0, reloads = 0;
    explicit Replica(fs::path path, Json initial) : root(std::move(path)), runtime(controlRevision(initial)) {
        fs::create_directory(root); persist(initial);
    }
    Json read() const { return {{"automation", readJson(root / "automation.json")}, {"drafts", readJson(root / "drafts.json")}, {"deployed", readJson(root / "deployed.json")}}; }
    void persist(const Json &value) {
        writeJson(root / "automation.json", value.at("automation"));
        if (failWrite) { failWrite = false; throw std::runtime_error("Interrupted after first file"); }
        writeJson(root / "drafts.json", value.at("drafts")); writeJson(root / "deployed.json", value.at("deployed"));
    }
};
struct Harness {
    fs::path root;
    std::map<std::string, std::unique_ptr<Replica>> replicas;
    Json role{{"member", "peer1"}, {"revision", 7}};
    Json initial, desired, candidate;
    bool quorum = true, failCas = false, losePrepareReply = false, loseReleaseReply = false;
    bool loseCommitReply = false, wrongReceipt = false, failValidation = false;
    std::vector<std::string> calls;
    explicit Harness(const fs::path &path) : root(path), initial(emptyControlConfiguration()), desired(initial) {
        fs::create_directory(root);
        initial["automation"]["scripts"].push_back({{"id", "old"}, {"source", "setTag('PLC','Old',1);"}});
        desired["automation"]["scripts"].push_back({{"id", "new"}, {"source", "setTag('PLC','New',2);"}});
        desired["drafts"].push_back({{"id", "draft-only"}, {"name", "Draft only"}, {"nodes", Json::array()}, {"edges", Json::array()}});
        for (const std::string member : {"peer1", "peer2"}) replicas[member] = std::make_unique<Replica>(root / member, initial);
        candidate = {{"configuration", desired}, {"revision", controlRevision(desired)},
            {"expected_revisions", {{"peer1", controlRevision(initial)}, {"peer2", controlRevision(initial)}}}};
    }
    Json plan() const { return fs::exists(root / "plan.json") ? readJson(root / "plan.json") : Json(nullptr); }
    ControlInstallStore store(const std::string &member) {
        auto &replica = *replicas.at(member);
        ControlInstallHooks hooks;
        hooks.read = [&] { return replica.read(); };
        hooks.validate = [&](const Json &value) { if (failValidation) throw std::runtime_error("Runtime validation failed"); normalizeControlConfiguration(value); };
        hooks.pause = [&](const std::string &id) {
            replica.paused = id;
            if (replica.failPause) { replica.failPause = false; throw std::runtime_error("Lost pause response"); }
        };
        hooks.fenced = [&](const std::string &id) { return replica.paused == id; };
        hooks.write = [&](const Json &value) { ++replica.writes; replica.persist(value); if (replica.dropFenceOnWrite) { replica.dropFenceOnWrite = false; replica.paused.clear(); } };
        hooks.reload = [&](const Json &value) {
            ++replica.reloads; replica.runtime = replica.wrongRuntime ? "wrong" : controlRevision(value);
            if (replica.failReload) { replica.failReload = false; throw std::runtime_error("Lost reload response"); }
        };
        hooks.runtimeRevision = [&] { return replica.runtime; };
        hooks.authorize = [&](const std::string &id, const std::string &revision, const std::string &action) {
            if (!quorum) return false;
            const auto current = plan();
            if (current.is_null() || current.at("operation_id") != id || current.at("candidate_revision") != revision) return false;
            const auto phase = current.at("phase").get<std::string>();
            if (action == "prepare") return phase == "preparing";
            if (action == "pause") return phase == "prepared";
            if (action == "install") return phase == "committed" || phase == "applied";
            if (action == "release") return phase == "applied" || phase == "completed";
            return action == "cancel" && (phase == "cancelling" || phase == "cancelled");
        };
        hooks.release = [&](const std::string &id) {
            if (replica.failRelease) { replica.failRelease = false; throw std::runtime_error("Release failed"); }
            if (replica.paused == id) replica.paused.clear();
        };
        return ControlInstallStore(replica.root / "recovery", std::move(hooks));
    }
    ControlApplyCoordinator coordinator() {
        ControlApplyHooks hooks;
        hooks.readPlan = [&] { return plan(); };
        hooks.authority = [&] { if (!quorum) throw std::runtime_error("Quorum unavailable"); return role; };
        hooks.savePlan = [&](const Json &before, const Json &next, const Json &authority) {
            if (!quorum || failCas || before != plan() || authority != role) return false;
            writeJson(root / "plan.json", next);
            if (loseCommitReply && next.at("phase") == "committed") { loseCommitReply = false; throw std::runtime_error("Lost commit reply"); }
            return true;
        };
        hooks.peer = [&](const std::string &member, const std::string &action, const Json &payload) {
            calls.push_back(member + ":" + action); auto local = store(member); const auto id = payload.at("operation_id").get<std::string>();
            Json result;
            if (action == "prepare") {
                result = local.prepare(id, payload.at("expected_revision"), payload.at("configuration"));
                if (losePrepareReply) { losePrepareReply = false; throw std::runtime_error("Lost preparation reply"); }
            } else if (action == "pause") result = local.pause(id);
            else if (action == "install") result = local.install(id);
            else if (action == "release") {
                result = local.release(id);
                if (loseReleaseReply) { loseReleaseReply = false; throw std::runtime_error("Lost release reply"); }
            } else if (action == "cancel") result = local.cancel(id, payload);
            else throw std::runtime_error("Unexpected participant action");
            if (wrongReceipt) result["candidate_revision"] = std::string(64, 'a');
            return result;
        };
        return ControlApplyCoordinator(std::move(hooks));
    }
    void commit() {
        coordinator().begin(operation, candidate);
        check(coordinator().step(operation).at("phase") == "prepared");
        check(coordinator().step(operation).at("phase") == "committed");
    }
};
int main() {
    char directory[] = "/tmp/opcbridge-control-install-XXXXXX";
    if (!mkdtemp(directory)) return 1;
    const fs::path root(directory);
    try {
        {
            Harness h(root / "normal");
            rejected([&] { h.store("peer1").prepare(operation, controlRevision(h.initial), h.desired); }); // No quorum intent.
            h.coordinator().begin(operation, h.candidate);
            h.losePrepareReply = true; rejected([&] { h.coordinator().step(operation); });
            check(h.store("peer1").status().at("phase") == "prepared");
            check(h.coordinator().step(operation).at("phase") == "prepared");
            check(h.replicas.at("peer1")->read() == h.initial);
            rejected([&] { h.store("peer1").install(operation); }); // Not committed.
            rejected([&] { h.store("peer1").release(operation); });
            h.loseCommitReply = true; rejected([&] { h.coordinator().step(operation); });
            check(h.plan().at("phase") == "committed");
            for (const auto &[member, replica] : h.replicas) check(replica->paused == operation && replica->writes == 0);
            check(h.store("peer1").status().at("pause_required") == true);
            h.replicas.at("peer2")->failWrite = true;
            rejected([&] { h.coordinator().step(operation); });
            check(h.store("peer2").status().at("phase") == "installing");
            check(h.replicas.at("peer1")->read() == h.initial);
            rejected([&] { h.coordinator().cancel(operation); });
            // The coordinator and local stores are reconstructed on every call.
            // A new active role resumes the already committed collection.
            h.role = {{"member", "peer2"}, {"revision", 8}};
            h.replicas.at("peer1")->failReload = true;
            rejected([&] { h.coordinator().step(operation); });
            check(h.store("peer1").status().at("phase") == "installed");
            check(h.plan().at("phase") == "committed");
            check(h.coordinator().step(operation).at("phase") == "applied");
            for (const auto &[member, replica] : h.replicas) {
                check(replica->read() == h.desired && replica->runtime == controlRevision(h.desired));
                check(replica->paused == operation);
                check(replica->read().at("deployed").empty()); // Draft was never deployed.
                check(readJson(replica->root / "recovery/current.json").at("original") == h.initial);
            }
            h.loseReleaseReply = true; rejected([&] { h.coordinator().step(operation); });
            check(h.plan().at("phase") == "applied");
            h.replicas.at("peer1")->runtime.clear(); // Reboot after a release reply was lost.
            check(h.coordinator().step(operation).at("phase") == "completed");
            for (const auto &[member, replica] : h.replicas) check(replica->paused.empty());
            check(h.coordinator().step(operation).at("phase") == "completed");
            auto next = h.candidate; next["expected_revisions"] = {{"peer1", controlRevision(h.desired)}, {"peer2", controlRevision(h.desired)}};
            h.coordinator().begin(another, next); h.coordinator().step(another);
            for (const auto &[member, replica] : h.replicas) check(fs::exists(replica->root / "recovery" / (std::string(operation) + ".recovery.json")));
        }
        {
            Harness h(root / "cancel"); h.coordinator().begin(operation, h.candidate);
            h.losePrepareReply = true; rejected([&] { h.coordinator().step(operation); });
            h.role = {{"member", "peer2"}, {"revision", 8}};
            rejected([&] { h.coordinator().step(operation); });
            check(h.coordinator().cancel(operation).at("phase") == "cancelling");
            check(h.coordinator().step(operation).at("phase") == "cancelled"); // Includes the peer never prepared.
            for (const auto &[member, replica] : h.replicas) check(replica->read() == h.initial && replica->paused.empty());
        }
        {
            Harness h(root / "verification"); h.commit();
            h.replicas.at("peer2")->wrongRuntime = true; rejected([&] { h.coordinator().step(operation); });
            check(h.plan().at("phase") == "committed");
            check(h.store("peer2").status().at("phase") == "installed");
            h.replicas.at("peer2")->wrongRuntime = false;
            check(h.coordinator().step(operation).at("phase") == "applied");
            h.replicas.at("peer1")->failRelease = true; rejected([&] { h.coordinator().step(operation); });
            check(h.plan().at("phase") == "applied");
            check(h.coordinator().step(operation).at("phase") == "completed");
        }
        {
            Harness h(root / "pause-restart"); h.coordinator().begin(operation, h.candidate); h.coordinator().step(operation);
            h.replicas.at("peer1")->failPause = true; rejected([&] { h.coordinator().step(operation); });
            check(h.store("peer1").status().at("pause_required") == true);
            check(h.plan().at("phase") == "prepared");
            h.replicas.at("peer1")->paused.clear(); // Runtime restart: durable pause requirement still exists.
            h.role = {{"member", "peer2"}, {"revision", 8}};
            h.coordinator().cancel(operation); check(h.coordinator().step(operation).at("phase") == "cancelled");
            check(h.store("peer1").status().at("pause_required") == false);
        }
        {
            Harness h(root / "lost-fence"); h.commit();
            h.replicas.at("peer2")->dropFenceOnWrite = true;
            rejected([&] { h.coordinator().step(operation); });
            check(h.store("peer2").status().at("phase") == "installing");
            check(h.replicas.at("peer2")->reloads == 0);
            check(h.coordinator().step(operation).at("phase") == "applied");
        }
        {
            Harness h(root / "stale"); h.coordinator().begin(operation, h.candidate); h.coordinator().step(operation);
            auto edited = h.initial; edited["automation"]["scripts"][0]["source"] = "different";
            h.replicas.at("peer2")->persist(edited);
            rejected([&] { h.coordinator().step(operation); });
            check(h.plan().at("phase") == "prepared");
            check(h.replicas.at("peer2")->read() == edited && h.replicas.at("peer2")->writes == 0);
            h.coordinator().cancel(operation); check(h.coordinator().step(operation).at("phase") == "cancelled");
        }
        {
            Harness h(root / "external-edit"); h.commit();
            auto edited = h.initial; edited["automation"]["scripts"][0]["source"] = "unexpected manual edit";
            h.replicas.at("peer2")->persist(edited);
            rejected([&] { h.coordinator().step(operation); });
            check(h.plan().at("phase") == "committed");
            check(h.replicas.at("peer2")->read() == edited && h.replicas.at("peer2")->writes == 0);
        }
        {
            Harness h(root / "authority"); h.coordinator().begin(operation, h.candidate);
            h.failCas = true; rejected([&] { h.coordinator().step(operation); }); check(h.plan().at("phase") == "preparing");
            h.failCas = false; h.wrongReceipt = true; rejected([&] { h.coordinator().step(operation); });
            h.wrongReceipt = false; h.coordinator().step(operation); h.coordinator().step(operation);
            h.quorum = false; rejected([&] { h.coordinator().step(operation); }); rejected([&] { h.store("peer1").install(operation); });
            for (const auto &[member, replica] : h.replicas) check(replica->writes == 0);
        }
        {
            Harness h(root / "workspace-revision");
            auto candidate = h.candidate; candidate["workspace_revision"] = std::string(64, 'a');
            const auto plan = h.coordinator().begin(operation, candidate);
            check(plan.at("workspace_revision") == std::string(64, 'a'));
            candidate["workspace_revision"] = std::string(64, 'b');
            rejected([&] { h.coordinator().begin(operation, candidate); });
        }
        {
            Harness h(root / "bad-storage"); h.coordinator().begin(operation, h.candidate); h.coordinator().step(operation);
            auto path = h.replicas.at("peer1")->root / "recovery/current.json";
            auto state = readJson(path); state["candidate"]["automation"]["scripts"][0]["source"] = "corruption"; writeJson(path, state);
            rejected([&] { h.store("peer1").status(); });
            chmod((h.replicas.at("peer2")->root / "recovery").c_str(), 0755);
            rejected([&] { h.store("peer2").status(); });
            rejected([&] { h.coordinator().begin("../bad", h.candidate); });
        }
        fs::remove_all(root);
        std::cout << checks << " durable control installation checks passed\n";
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; fs::remove_all(root); return 1; }
}
