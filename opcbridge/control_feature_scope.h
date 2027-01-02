#pragma once
#include "../redundancy/native_common.h"
#include <mutex>
#include <chrono>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>

// A completed component setup is durable and monotonic. A missing file means
// the feature has never been configured; loss after detection fails closed.
class ControlFeatureScope {
public:
    explicit ControlFeatureScope(std::filesystem::path path) : path_(std::move(path)) {}
    void configurePath(std::filesystem::path path) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (path_ == path) return;
        path_ = std::move(path); automation_ = flow_ = false; refresh_ = {};
    }
    bool enabled(const std::string &component) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (component != "automation" && component != "flow") throw std::invalid_argument("Unknown control component.");
        const auto now = std::chrono::steady_clock::now();
        if (now >= refresh_) {
            refresh_ = now + std::chrono::milliseconds(50);
            try {
                if (std::filesystem::exists(path_)) {
                    const auto value = opcbridge::redundancy::readJson(path_);
                    if (!value.is_object() || !value.at("flow").is_boolean() || !value.at("automation").is_boolean()) throw std::runtime_error("Invalid component setup state.");
                    automation_ = automation_ || value.at("automation").get<bool>();
                    flow_ = flow_ || value.at("flow").get<bool>();
                }
            } catch (const std::exception &) { automation_ = flow_ = true; }
        }
        return component == "automation" ? automation_ : flow_;
    }
    void enable(const std::string &component) {
        if (component != "automation" && component != "flow") throw std::invalid_argument("Unknown control component.");
        std::lock_guard<std::mutex> lock(mutex_);
        const auto lockPath = path_.string() + ".lock";
        const int fd = open(lockPath.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) throw std::runtime_error("Cannot lock component setup state.");
        struct FileLock { int fd; ~FileLock() { flock(fd, LOCK_UN); close(fd); } } fileLock{fd};
        if (flock(fd, LOCK_EX)) throw std::runtime_error("Cannot lock component setup state.");
        auto value = std::filesystem::exists(path_) ? opcbridge::redundancy::readJson(path_) : opcbridge::redundancy::Json{{"flow", false}, {"automation", false}};
        if (!value.is_object() || !value.at("flow").is_boolean() || !value.at("automation").is_boolean()) throw std::runtime_error("Invalid component setup state.");
        value[component] = true;
        opcbridge::redundancy::writeJson(path_, value);
        automation_ = automation_ || value.at("automation").get<bool>(); flow_ = flow_ || value.at("flow").get<bool>();
        refresh_ = {};
    }
private:
    std::filesystem::path path_;
    std::mutex mutex_;
    bool automation_ = false, flow_ = false;
    std::chrono::steady_clock::time_point refresh_{};
};
