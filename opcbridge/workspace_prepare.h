#pragma once

#include "runtime_config_state.h"

#include <filesystem>
#include <set>
#include <stdexcept>

inline RuntimeConfigState::Snapshot prepare_workspace_candidate(
    const RuntimeConfigState::Snapshot &saved,
    const nlohmann::json &writes,
    const nlohmann::json &deletions)
{
    namespace fs = std::filesystem;
    if (!saved.error.empty()) throw std::invalid_argument("The saved Workspace could not be read.");
    if (!writes.is_object() || !deletions.is_array())
        throw std::invalid_argument("Expected connection and tag file writes and deletions.");

    auto validPath = [](const std::string &name) {
        const fs::path path(name);
        const auto parent = path.parent_path().string();
        return (parent == "connections" || parent == "tags") &&
            (path.extension() == ".json" || (parent == "tags" && path.extension() == ".jsonc")) &&
            path.filename().string().front() != '.' &&
            name.find_first_of("\\\r\n") == std::string::npos && name.find('\0') == std::string::npos;
    };

    auto candidate = saved;
    std::set<std::string> changed;
    for (const auto &entry : deletions) {
        const auto path = entry.get<std::string>();
        if (!validPath(path) || !changed.insert(path).second)
            throw std::invalid_argument("Invalid or repeated Workspace deletion.");
        if (!candidate.files.erase(path))
            throw std::invalid_argument("A file selected for deletion no longer exists.");
    }
    for (const auto &[path, value] : writes.items()) {
        if (!validPath(path) || !value.is_object() || !changed.insert(path).second)
            throw std::invalid_argument("Invalid or overlapping Workspace write.");
        candidate.files[path] = value;
    }
    return candidate;
}
