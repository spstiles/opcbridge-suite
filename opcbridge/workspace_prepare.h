#pragma once

#include "runtime_config_state.h"
#include "workspace_prepared_store.h"

#include <filesystem>
#include <set>
#include <stdexcept>

inline bool workspaceFilePath(const std::string &name)
{
    const std::filesystem::path path(name);
    const auto parent = path.parent_path().string();
    return (parent == "connections" || parent == "tags") &&
        (path.extension() == ".json" || (parent == "tags" && path.extension() == ".jsonc")) &&
        path.filename().string().front() != '.' &&
        name.find_first_of("\\\r\n") == std::string::npos && name.find('\0') == std::string::npos;
}

inline RuntimeConfigState::Snapshot prepare_workspace_candidate(
    const RuntimeConfigState::Snapshot &saved,
    const nlohmann::json &writes,
    const nlohmann::json &deletions)
{
    if (!saved.error.empty()) throw std::invalid_argument("The saved Workspace could not be read.");
    if (!writes.is_object() || !deletions.is_array())
        throw std::invalid_argument("Expected connection and tag file writes and deletions.");

    auto candidate = saved;
    std::set<std::string> changed;
    for (const auto &entry : deletions) {
        const auto path = entry.get<std::string>();
        if (!workspaceFilePath(path) || !changed.insert(path).second)
            throw std::invalid_argument("Invalid or repeated Workspace deletion.");
        if (!candidate.files.erase(path))
            throw std::invalid_argument("A file selected for deletion no longer exists.");
    }
    for (const auto &[path, value] : writes.items()) {
        if (!workspaceFilePath(path) || !value.is_object() || !changed.insert(path).second)
            throw std::invalid_argument("Invalid or overlapping Workspace write.");
        candidate.files[path] = value;
    }

    auto connectionIds = [](const auto &files) {
        std::set<std::string> ids;
        for (const auto &[path, config] : files) {
            if (path.rfind("connections/", 0) != 0) continue;
            const auto id = config.value("id", std::string{});
            if (!id.empty()) ids.insert(id);
        }
        return ids;
    };
    const auto previousIds = connectionIds(saved.files);
    const auto remainingIds = connectionIds(candidate.files);
    for (const auto &[path, config] : saved.files) {
        if (path.rfind("tags/", 0) != 0 || changed.count(path) || !config.is_object()) continue;
        const auto owner = config.find("connection_id");
        if (owner == config.end() || !owner->is_string()) continue;
        const auto &id = owner->get_ref<const std::string &>();
        if (previousIds.count(id) && !remainingIds.count(id)) candidate.files.erase(path);
    }
    return candidate;
}

template<class ReadJson, class WriteFile>
void recover_workspace_install(const std::filesystem::path &root, ReadJson read, WriteFile write)
{
    namespace fs = std::filesystem;
    WorkspacePreparedStore store(root);
    const auto journal = store.installing();
    if (journal.is_null()) return;
    const auto base = journal.at("base_files").get<RuntimeConfigState::Files>();
    const auto target = journal.at("files").get<RuntimeConfigState::Files>();
    const auto saved = RuntimeConfigState::capture(root, read);
    if (!saved.error.empty()) throw std::runtime_error(saved.error);
    std::set<std::string> paths;
    for (const auto &files : {&base, &target, &saved.files}) {
        for (const auto &entry : *files) paths.insert(entry.first);
    }
    auto matches = [](const auto &left, const auto &right, const auto &path) {
        const auto a = left.find(path);
        const auto b = right.find(path);
        return a == left.end() || b == right.end() ?
            a == left.end() && b == right.end() : a->second == b->second;
    };
    for (const auto &path : paths) {
        const auto file = root / path;
        if (!workspaceFilePath(path) || fs::is_symlink(file.parent_path()) || fs::is_symlink(file) ||
            (fs::exists(file) && !fs::is_regular_file(file)) ||
            (!matches(saved.files, base, path) && !matches(saved.files, target, path))) {
            throw std::runtime_error("The saved Workspace conflicts with its installation journal.");
        }
    }
    std::set<fs::path> directories;
    for (const auto &path : paths) {
        if (matches(base, target, path)) continue;
        const auto file = root / path;
        const auto next = target.find(path);
        if (next == target.end()) {
            fs::remove(file);
        } else {
            if (!matches(saved.files, target, path)) write(file.string(), next->second.dump(2) + "\n");
            const int fd = open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (fd < 0) throw std::runtime_error("Could not open the installed Workspace file.");
            const int result = fsync(fd);
            close(fd);
            if (result != 0) throw std::runtime_error("Could not flush the installed Workspace file.");
        }
        if (fs::exists(file.parent_path())) directories.insert(file.parent_path());
    }
    for (const auto &directory : directories) WorkspacePreparedStore::syncDirectory(directory);
    WorkspacePreparedStore::syncDirectory(root);
    const auto installed = RuntimeConfigState::capture(root, read);
    if (!installed.error.empty() || installed.files != target)
        throw std::runtime_error("The saved Workspace does not match the committed revision.");
    store.finishInstall();
}
