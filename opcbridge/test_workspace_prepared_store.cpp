#include "workspace_prepare.h"

#include <cassert>
#include <cstdlib>

int main() {
    namespace fs = std::filesystem;
    char root[] = "/tmp/opcbridge-prepared-test-XXXXXX";
    assert(mkdtemp(root));
    const auto id = "00000000-0000-0000-0000-000000000001";
    const WorkspacePreparedStore store(root);
    const WorkspacePreparedStore::Json candidate = {
        {"candidate_revision", "example"},
        {"files", {{"connections/sample.json", {{"id", "sample"}}}}}
    };
    store.save(id, candidate);
    store.save(id, candidate);
    assert(WorkspacePreparedStore(root).load(id) == candidate);

    const auto directory = fs::path(root) / ".workspace-prepared";
    const auto file = directory / (std::string(id) + ".json");
    assert((fs::status(directory).permissions() & fs::perms::group_all) == fs::perms::none);
    assert((fs::status(file).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
    try {
        store.save(id, {{"candidate_revision", "different"}});
        assert(false);
    } catch (const std::invalid_argument &) {}
    assert(store.load(id) == candidate);

    try {
        store.save("../unsafe", candidate);
        assert(false);
    } catch (const std::invalid_argument &) {}

    const auto installId = "00000000-0000-0000-0000-000000000002";
    const auto oldPath = fs::path(root) / "connections/old.json";
    const auto newPath = fs::path(root) / "tags/new.json";
    auto read = [](const std::string &path) {
        std::ifstream input(path);
        return nlohmann::json::parse(input);
    };
    auto write = [](const std::string &path, const std::string &data) {
        fs::create_directories(fs::path(path).parent_path());
        std::ofstream output(path);
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output << data;
        output.close();
    };
    write(oldPath, R"({"id":"old"})");
    const nlohmann::json install = {
        {"base_files", {{"connections/old.json", {{"id", "old"}}}}},
        {"files", {{"tags/new.json", {{"connection_id", "_memory"}}}}}
    };
    store.save(installId, install);
    store.beginInstall(installId, install);
    try {
        recover_workspace_install(root, read, [](const auto &, const auto &) {
            throw std::runtime_error("Interrupted before writing the new file.");
        });
        assert(false);
    } catch (const std::runtime_error &) {}
    assert(!fs::exists(oldPath));
    assert(!fs::exists(newPath));
    assert(WorkspacePreparedStore(root).installing() == install);
    recover_workspace_install(root, read, write);
    assert(read(newPath) == install.at("files").at("tags/new.json"));
    assert(store.installing().is_null());
    recover_workspace_install(root, read, write);
    fs::remove_all(root);
}
