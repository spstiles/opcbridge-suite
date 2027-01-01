#pragma once
#include "control_config.h"
#include <sys/file.h>

namespace opcbridge::redundancy {
// Runtime adapters must supply real validation, quiescence and quorum proofs.
// This engine deliberately cannot authorize an installation by itself.
struct ControlInstallHooks {
    std::function<Json()> read;
    std::function<void(const Json &)> validate;
    std::function<void(const std::string &)> pause;
    std::function<bool(const std::string &)> fenced;
    std::function<void(const Json &)> write;
    std::function<void(const Json &)> reload;
    std::function<std::string()> runtimeRevision;
    std::function<bool(const std::string &, const std::string &, const std::string &)> authorize;
    std::function<void(const std::string &)> release;
};

class ControlInstallStore {
public:
    ControlInstallStore(fs::path directory, ControlInstallHooks hooks)
        : directory_(std::move(directory)), hooks_(std::move(hooks))
    {
        if (!hooks_.read || !hooks_.validate || !hooks_.pause || !hooks_.fenced || !hooks_.write ||
            !hooks_.reload || !hooks_.runtimeRevision || !hooks_.authorize || !hooks_.release)
            throw std::invalid_argument("Control installation requires complete runtime adapters.");
    }
    Json status() const
    {
        Lock lock(directory_); const auto state = load();
        if (state.is_null()) return {{"phase", "none"}};
        return summary(state);
    }
    Json prepare(const std::string &operation, const std::string &expected, const Json &candidate)
    {
        requireOperation(operation);
        const auto normalized = normalizeControlConfiguration(candidate);
        const auto revision = controlRevision(normalized);
        if (!hooks_.authorize(operation, revision, "prepare")) throw std::runtime_error("The cluster has not authorized this control preparation.");
        Lock lock(directory_); const auto existing = load();
        if (!existing.is_null()) {
            if (existing.at("operation_id") == operation) {
                if (existing.at("candidate") != normalized || existing.at("expected_revision") != expected)
                    throw std::runtime_error("That control operation already has a different collection.");
                if (existing.at("phase") == "cancelled") throw std::runtime_error("That control operation was cancelled.");
                return summary(existing);
            }
            if (existing.at("phase") != "released" && existing.at("phase") != "cancelled")
                throw std::runtime_error("Another control installation needs to finish or be cancelled.");
            archive(existing);
        }
        const auto current = normalizeControlConfiguration(hooks_.read());
        if (controlRevision(current) != expected) throw std::runtime_error("Control configuration changed after preview. Reopen setup.");
        hooks_.validate(normalized); // Must not emit events or mutate running definitions.
        Json state{{"version", 1}, {"operation_id", operation}, {"phase", "prepared"},
            {"expected_revision", expected}, {"candidate_revision", revision}, {"original", current}, {"candidate", normalized}, {"pause_requested", false}};
        save(state); return summary(state);
    }
    Json pause(const std::string &operation)
    {
        Lock lock(directory_); auto state = requireState(operation);
        if (state.at("phase") != "prepared") throw std::runtime_error("Only a prepared control collection can begin its installation pause.");
        authorize(state, "pause");
        state["pause_requested"] = true; save(state); // Startup must honor this before any output execution.
        hooks_.pause(operation);
        authorize(state, "pause");
        if (!hooks_.fenced(operation)) throw std::runtime_error("Control execution has not confirmed its installation pause.");
        hooks_.validate(state.at("candidate"));
        if (controlRevision(hooks_.read()) != state.at("expected_revision")) throw std::runtime_error("Control configuration changed before commit.");
        auto result = summary(state); result["fenced"] = true; return result;
    }
    Json install(const std::string &operation)
    {
        Lock lock(directory_); auto state = requireState(operation);
        if (state.at("phase") == "cancelling" || state.at("phase") == "cancelled")
            throw std::runtime_error("This control installation is no longer pending.");
        authorize(state, "install");
        if (!state.at("pause_requested").get<bool>()) throw std::runtime_error("The installation pause was not durably prepared.");
        hooks_.pause(operation); requireFence(state);
        hooks_.validate(state.at("candidate"));
        if (state.at("phase") == "released") {
            state["phase"] = hooks_.runtimeRevision() == state.at("candidate_revision") ? "verified" : "installed";
            save(state);
        }
        if (state.at("phase") == "prepared") {
            if (controlRevision(hooks_.read()) != state.at("expected_revision"))
                throw std::runtime_error("Control configuration changed after preparation.");
            state["phase"] = "installing"; save(state); // Intent is durable before any file changes.
        }
        if (state.at("phase") == "installing") {
            requireFence(state);
            hooks_.write(state.at("candidate")); // Idempotent: replay all files after an interrupted write.
            requireFence(state);
            if (controlRevision(hooks_.read()) != state.at("candidate_revision"))
                throw std::runtime_error("Installed control files did not verify.");
            state["phase"] = "installed"; save(state);
        }
        if (controlRevision(hooks_.read()) != state.at("candidate_revision"))
            throw std::runtime_error("Installed control files changed before runtime verification.");
        requireFence(state);
        if (state.at("phase") != "verified" || hooks_.runtimeRevision() != state.at("candidate_revision")) {
            hooks_.reload(state.at("candidate"));
            requireFence(state);
            if (hooks_.runtimeRevision() != state.at("candidate_revision"))
                throw std::runtime_error("The runtime has not confirmed the installed control configuration.");
            state["phase"] = "verified"; save(state);
        }
        requireFence(state);
        return summary(state); // Execution remains paused until cluster completion is proved.
    }
    Json release(const std::string &operation)
    {
        Lock lock(directory_); auto state = requireState(operation);
        if (state.at("phase") != "verified" && state.at("phase") != "released")
            throw std::runtime_error("Control installation must verify before it can be released.");
        authorize(state, "release"); // Requires both peers verified, not merely a committed plan.
        if (state.at("phase") == "verified" && !hooks_.fenced(operation)) throw std::runtime_error("Control execution lost its installation pause.");
        if (controlRevision(hooks_.read()) != state.at("candidate_revision") || hooks_.runtimeRevision() != state.at("candidate_revision"))
            throw std::runtime_error("Control configuration is not ready to resume execution.");
        if (state.at("phase") != "released") { state["phase"] = "released"; save(state); }
        hooks_.release(operation); // Retry also handles a lost release reply.
        return summary(state);
    }
    Json cancel(const std::string &operation, const Json &unpreparedIntent = nullptr)
    {
        requireOperation(operation); Lock lock(directory_); auto state = load();
        if (state.is_null()) {
            const auto revision = controlRevision(unpreparedIntent.at("configuration"));
            if (!hooks_.authorize(operation, revision, "cancel")) throw std::runtime_error("The cluster has not authorized cancellation.");
            return {{"operation_id", operation}, {"candidate_revision", revision}, {"expected_revision", unpreparedIntent.at("expected_revision")}, {"phase", "cancelled"}};
        }
        if (state.at("operation_id") != operation) throw std::runtime_error("The control installation operation changed.");
        if (state.at("phase") != "prepared" && state.at("phase") != "cancelling" && state.at("phase") != "cancelled")
            throw std::runtime_error("A committed control installation cannot be discarded.");
        authorize(state, "cancel"); // Coordinator must prove that no commit exists.
        if (state.at("phase") == "cancelled") return summary(state);
        state["phase"] = "cancelling"; save(state);
        hooks_.release(operation);
        state["phase"] = "cancelled"; save(state); return summary(state);
    }
private:
    class Lock {
    public:
        explicit Lock(const fs::path &directory) {
            if (mkdir(directory.c_str(), 0700) && errno != EEXIST) throw std::runtime_error("Could not create control recovery storage.");
            struct stat info{};
            if (lstat(directory.c_str(), &info) || !S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 077))
                throw std::runtime_error("Control recovery storage is unavailable or has unsafe permissions.");
            descriptor_ = open((directory / ".lock").c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (descriptor_ < 0) throw std::runtime_error("Could not lock control recovery storage.");
            if (fstat(descriptor_, &info) || !S_ISREG(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 077) || flock(descriptor_, LOCK_EX)) {
                close(descriptor_); throw std::runtime_error("Control recovery storage lock is unavailable.");
            }
            try { syncDirectory(directory.parent_path()); }
            catch (...) { close(descriptor_); throw; }
        }
        ~Lock() { flock(descriptor_, LOCK_UN); close(descriptor_); }
        Lock(const Lock &) = delete;
        Lock &operator=(const Lock &) = delete;
    private:
        int descriptor_ = -1;
    };
    static void requireOperation(const std::string &operation)
    {
        if (!std::regex_match(operation, std::regex("[a-f0-9]{8}(-[a-f0-9]{4}){3}-[a-f0-9]{12}")))
            throw std::invalid_argument("Invalid control installation operation.");
    }
    Json load() const
    {
        const auto path = directory_ / "current.json"; struct stat info{};
        if (lstat(path.c_str(), &info)) {
            if (errno == ENOENT) return nullptr;
            throw std::runtime_error("Could not read control installation state.");
        }
        if (!S_ISREG(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 077))
            throw std::runtime_error("Control installation state has unsafe permissions.");
        const auto state = Json::parse(readText(path, 40 * 1024 * 1024));
        requireOperation(state.at("operation_id"));
        const std::set<std::string> phases{"prepared", "installing", "installed", "verified", "released", "cancelling", "cancelled"};
        if (state.at("version") != 1 || !state.at("pause_requested").is_boolean() || !phases.count(state.at("phase").get<std::string>()) ||
            controlRevision(state.at("original")) != state.at("expected_revision") ||
            controlRevision(state.at("candidate")) != state.at("candidate_revision"))
            throw std::runtime_error("Control installation recovery data did not verify.");
        return state;
    }
    Json requireState(const std::string &operation) const
    {
        requireOperation(operation); const auto state = load();
        if (state.is_null() || state.at("operation_id") != operation) throw std::runtime_error("The control installation operation changed.");
        return state;
    }
    static Json summary(const Json &state)
    { return {{"operation_id", state.at("operation_id")}, {"phase", state.at("phase")},
        {"expected_revision", state.at("expected_revision")}, {"candidate_revision", state.at("candidate_revision")},
        {"pause_required", state.at("pause_requested") == true && state.at("phase") != "released" && state.at("phase") != "cancelled"}}; }
    void save(const Json &state) const { writeJson(directory_ / "current.json", state); }
    void archive(const Json &state) const
    {
        const auto path = directory_ / (state.at("operation_id").get<std::string>() + ".recovery.json");
        if (fs::exists(path)) {
            if (Json::parse(readText(path, 40 * 1024 * 1024)) != state) throw std::runtime_error("A retained control recovery record does not match.");
        } else writeJson(path, state);
    }
    void authorize(const Json &state, const std::string &action) const
    {
        if (!hooks_.authorize(state.at("operation_id"), state.at("candidate_revision"), action))
            throw std::runtime_error("The cluster has not authorized this control installation step.");
    }
    void requireFence(const Json &state) const
    {
        authorize(state, "install");
        if (!hooks_.fenced(state.at("operation_id"))) throw std::runtime_error("Control execution has not confirmed its installation pause.");
    }
    fs::path directory_;
    ControlInstallHooks hooks_;
};
} // namespace opcbridge::redundancy
