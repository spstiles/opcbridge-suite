#pragma once
#include "workspace_prepare.h"
#include <functional>

// Replacement restores an already-applied source snapshot, without modifying
// node-local alarms, historian, reports, identity or other service settings.
class ReplacementWorkspaceStore {
public:
    using Json = nlohmann::json;
    using Digest = std::function<std::string(const std::string &)>;
    static constexpr std::size_t maximumBytes = 48 * 1024 * 1024;
    ReplacementWorkspaceStore(std::filesystem::path root, Digest digest) : root_(std::move(root)), digest_(std::move(digest)) {}
    static std::string operationId(const std::string &id) {
        if (!std::regex_match(id, std::regex("[a-f0-9]{32}"))) throw std::invalid_argument("Invalid replacement operation.");
        return id.substr(0,8) + "-" + id.substr(8,4) + "-" + id.substr(12,4) + "-" + id.substr(16,4) + "-" + id.substr(20);
    }
    template<class ReadJson>
    Json prepare(const std::string &id, const Json &files, const std::string &revision, ReadJson read) const {
        const auto operation = operationId(id);
        if (!files.is_object() || files.dump().size() > maximumBytes || digest_(files.dump()) != revision)
            throw std::invalid_argument("The replacement Workspace does not match the confirmed source revision.");
        for (const auto &entry : files.items()) if (!workspaceFilePath(entry.key())) throw std::invalid_argument("Invalid replacement Workspace path.");
        const WorkspacePreparedStore store(root_);
        const auto file = root_ / ".workspace-prepared" / (operation + ".json");
        if (std::filesystem::exists(file)) {
            const auto candidate = store.load(operation);
            if (candidate.at("candidate_revision") != revision || candidate.at("files") != files)
                throw std::invalid_argument("This replacement already prepared a different Workspace.");
            return candidate;
        }
        const auto saved = RuntimeConfigState::capture(root_, read);
        if (!saved.error.empty()) throw std::runtime_error(saved.error);
        Json candidate{{"expected_revision", digest_(Json(saved.files).dump())}, {"candidate_revision", revision}, {"base_files", saved.files}, {"files", files}};
        store.save(operation, candidate);
        return candidate;
    }
    template<class ReadJson, class WriteFile>
    void install(const std::string &id, const Json &candidate, ReadJson read, WriteFile write) const {
        const auto operation = operationId(id);
        const WorkspacePreparedStore store(root_);
        if (store.load(operation) != candidate) throw std::runtime_error("The prepared replacement Workspace changed.");
        const auto saved = RuntimeConfigState::capture(root_, read);
        const auto &base = candidate.at("base_files"), &target = candidate.at("files");
        if (!saved.error.empty() || digest_(base.dump()) != candidate.at("expected_revision") || digest_(target.dump()) != candidate.at("candidate_revision"))
            throw std::runtime_error("The replacement Workspace recovery state changed.");
        const auto pending = store.installing();
        if (!pending.is_null() && pending != candidate) throw std::runtime_error("Another Workspace installation needs recovery.");
        if (pending.is_null() && Json(saved.files) != base && Json(saved.files) != target)
            throw std::runtime_error("The replacement Workspace changed after preparation.");
        if (pending.is_null() && Json(saved.files) == target) return;
        store.beginInstall(operation, candidate);
        recover_workspace_install(root_, read, write);
    }
private:
    std::filesystem::path root_;
    Digest digest_;
};
