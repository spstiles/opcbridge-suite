#include "workspace_replacement.h"
#include "redundancy_sessions.h"
#include <cassert>
#include <fstream>
#include <iostream>

int main() {
    namespace fs = std::filesystem;
    using Json = nlohmann::json;
    char rootName[] = "/tmp/opcbridge-workspace-replacement-XXXXXX";
    assert(mkdtemp(rootName));
    const fs::path root(rootName);
    try {
        auto read = [](const std::string &path) { std::ifstream input(path); return Json::parse(input); };
        auto write = [](const std::string &path, const std::string &value) {
            fs::create_directories(fs::path(path).parent_path());
            std::ofstream output(path); output.exceptions(std::ios::badbit | std::ios::failbit); output << value;
        };
        auto rejects = [](auto function) { bool failed = false; try { function(); } catch (const std::exception &) { failed = true; } assert(failed); };
        const std::string id(32, 'a');
        const auto digest = RedundancySessions::digest;
        ReplacementWorkspaceStore store(root, digest);
        write((root / "connections/old.json").string(), "{\"id\":\"old\"}");
        write((root / "tags/old.json").string(), "{\"connection_id\":\"old\",\"tags\":[]}");
        const std::string local = "node-local settings must remain unchanged\n";
        for (const auto name : {"identity.json", "passwords.jsonc", "alarms.json", "historian.json", "report/reports.json"}) write((root / name).string(), local);
        const Json files{{"connections/new.json", {{"id", "new"}, {"gateway", "192.0.2.8"}}},
            {"tags/new.jsonc", {{"connection_id", "new"}, {"tags", Json::array({{{"name", "TestInt"}, {"type", "int16"}}})}}}};
        const auto revision = digest(files.dump());
        rejects([&] { store.prepare("../escape", files, revision, read); });
        rejects([&] { store.prepare(id, files, std::string(64, '0'), read); });
        auto escaped = files; escaped["tags/../../identity.json"] = Json::object();
        rejects([&] { store.prepare(id, escaped, digest(escaped.dump()), read); });
        const auto candidate = store.prepare(id, files, revision, read);
        assert(store.prepare(id, files, revision, read) == candidate);
        auto different = files; different["connections/new.json"]["gateway"] = "192.0.2.9";
        rejects([&] { store.prepare(id, different, digest(different.dump()), read); });
        assert(fs::exists(root / "connections/old.json") && !fs::exists(root / "connections/new.json"));
        int writes = 0;
        rejects([&] { store.install(id, candidate, read, [&](const auto &path, const auto &value) {
            write(path, value); if (++writes == 1) throw std::runtime_error("Simulated power loss after first file");
        }); });
        assert(!WorkspacePreparedStore(root).installing().is_null());
        ReplacementWorkspaceStore restarted(root, digest);
        assert(restarted.prepare(id, files, revision, read) == candidate);
        restarted.install(id, candidate, read, write);
        assert(WorkspacePreparedStore(root).installing().is_null());
        assert(Json(RuntimeConfigState::capture(root, read).files) == files);
        assert(!fs::exists(root / "connections/old.json") && !fs::exists(root / "tags/old.json"));
        restarted.install(id, candidate, read, write); // Lost success reply.
        for (const auto name : {"identity.json", "passwords.jsonc", "alarms.json", "historian.json", "report/reports.json"}) {
            std::ifstream input(root / name); assert(std::string(std::istreambuf_iterator<char>(input), {}) == local);
        }
        write((root / "connections/new.json").string(), "{\"id\":\"external-change\"}");
        rejects([&] { restarted.install(id, candidate, read, write); });
        auto altered = candidate; altered["expected_revision"] = "changed";
        rejects([&] { restarted.install(id, altered, read, write); });
        fs::remove_all(root); std::cout << "Replacement Workspace persistence checks passed\n";
    } catch (...) { fs::remove_all(root); throw; }
}
