#pragma once
#include "control_execution_gate.h"
#include "../redundancy/control_config.h"

// Local Automation installation primitive. Cluster authorization and the durable
// candidate/original journal are provided by ControlInstallStore, not this API.
class AutomationInstallRuntime {
public:
    using Json = nlohmann::json;
    using Validate = std::function<void(const Json &)>;
    using Loaded = std::function<Json()>;
    using Reload = std::function<void()>;
    AutomationInstallRuntime(std::filesystem::path root, ControlExecutionGate &gate, Validate validate, Loaded loaded, Reload reload)
        : root_(std::move(root)), gate_(gate), validate_(std::move(validate)), loaded_(std::move(loaded)), reload_(std::move(reload)) {
        if (!validate_ || !loaded_ || !reload_) throw std::invalid_argument("Automation installation requires runtime adapters.");
    }
    void restore() { std::lock_guard<std::mutex> lock(mutex_); restoreLocked(); }
    Json saved() const {
        const auto path = root_ / "logic.json";
        if (!std::filesystem::exists(path)) return {{"version", 2}, {"scripts", Json::array()}, {"blocks", Json::array()}};
        const auto text = opcbridge::redundancy::readText(path);
        return Json::parse(text, nullptr, true, true);
    }
    static std::string revision(const Json &configuration) {
        auto bundle = opcbridge::redundancy::emptyControlConfiguration(); bundle["automation"] = configuration;
        return opcbridge::redundancy::controlRevision(bundle);
    }
    void validate(const Json &configuration) const { (void)revision(configuration); validate_(configuration); }
    void pause(const std::string &operation) {
        requireOperation(operation); std::lock_guard<std::mutex> lock(mutex_); restoreLocked();
        if (gate_.paused() && operation_ != operation) throw std::runtime_error("Another operation owns the Automation installation pause.");
        operation_ = operation; // Retain ownership for retry even if persistence fails.
        try { persist(operation, true); } catch (...) { gate_.pause(); throw; }
        gate_.pause();
    }
    bool fenced() const { return gate_.fenced(); }
    void cancel(const std::string &operation) {
        std::lock_guard<std::mutex> lock(mutex_); restoreLocked(); requireOperation(operation);
        if (!gate_.paused()) return; // A preparation can be cancelled before either component paused.
        if (operation_ != operation) throw std::runtime_error("Another operation owns the Automation installation pause.");
        if (revision(saved()) != revision(loaded_())) throw std::runtime_error("Automation definitions must verify before cancelling the pause.");
        persist(operation, false); gate_.resume();
    }
    void write(const std::string &operation, const Json &configuration) {
        std::lock_guard<std::mutex> lock(mutex_); requirePaused(operation); validate(configuration);
        opcbridge::redundancy::writeJson(root_ / "logic.json", configuration);
    }
    void reload(const std::string &operation, const Json &configuration) {
        std::lock_guard<std::mutex> lock(mutex_); requirePaused(operation); validate(configuration);
        if (revision(saved()) != revision(configuration)) throw std::runtime_error("Saved Automation definitions changed before reload.");
        bool unchanged = false;
        try {
            const auto loaded = loaded_();
            unchanged = loaded.is_object() && revision(loaded) == revision(configuration);
        } catch (const std::exception &) {
            // An incomplete runtime snapshot must be repaired by reload, then
            // proved again; it cannot qualify for the unchanged fast path.
        }
        if (unchanged) return;
        reload_();
        if (revision(loaded_()) != revision(configuration)) throw std::runtime_error("Automation runtime did not confirm the selected definitions.");
    }
    void resume(const std::string &operation) {
        std::lock_guard<std::mutex> lock(mutex_); restoreLocked(); requireOperation(operation);
        if (operation_ != operation) throw std::runtime_error("The Automation installation operation changed.");
        if (revision(saved()) != revision(loaded_())) throw std::runtime_error("Saved Automation definitions do not match the loaded runtime.");
        persist(operation, false); gate_.resume();
    }
private:
    static void requireOperation(const std::string &operation) {
        if (!std::regex_match(operation, std::regex("[a-f0-9]{8}(-[a-f0-9]{4}){3}-[a-f0-9]{12}")))
            throw std::invalid_argument("Invalid Automation installation operation.");
    }
    void restoreLocked() {
        if (restored_) return;
        const auto path = root_ / ".automation-control-pause.json"; struct stat info{};
        if (lstat(path.c_str(), &info)) {
            if (errno == ENOENT) { restored_ = true; return; }
            gate_.pause(); throw std::runtime_error("Could not read the Automation installation pause.");
        }
        gate_.pause(); // Fail closed before inspecting potentially damaged recovery data.
        if (!S_ISREG(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 077)) throw std::runtime_error("Unsafe Automation installation pause file.");
        const auto record = opcbridge::redundancy::readJson(path);
        if (!record.at("paused").is_boolean() || !record.at("operation_id").is_string()) throw std::runtime_error("Invalid Automation installation pause file.");
        operation_ = record.at("operation_id").get<std::string>(); requireOperation(operation_);
        if (!record.at("paused").get<bool>()) gate_.resume();
        restored_ = true;
    }
    void requirePaused(const std::string &operation) {
        restoreLocked(); requireOperation(operation);
        if (operation_ != operation || !gate_.fenced()) throw std::runtime_error("Automation execution must confirm this operation's installation pause.");
    }
    void persist(const std::string &operation, bool paused) const {
        opcbridge::redundancy::writeJson(root_ / ".automation-control-pause.json", {{"operation_id", operation}, {"paused", paused}});
    }
    std::filesystem::path root_;
    ControlExecutionGate &gate_;
    Validate validate_;
    Loaded loaded_;
    Reload reload_;
    std::mutex mutex_;
    std::string operation_;
    bool restored_ = false;
};
