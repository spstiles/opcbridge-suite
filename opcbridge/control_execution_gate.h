#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

// A role grant answers who may execute. This separate boundary drains local
// execution for configuration installation and invalidates all queued old work,
// even if the same active-role grant is still current after installation.
class ControlExecutionGate {
public:
    using Generation = std::uint64_t;
    class Lease {
    public:
        Lease() = default;
        Lease(Lease &&other) noexcept : owner_(std::exchange(other.owner_, nullptr)) {}
        Lease &operator=(Lease &&other) noexcept {
            if (this != &other) { reset(); owner_ = std::exchange(other.owner_, nullptr); }
            return *this;
        }
        Lease(const Lease &) = delete;
        Lease &operator=(const Lease &) = delete;
        ~Lease() { reset(); }
        explicit operator bool() const { return owner_ != nullptr; }
    private:
        friend class ControlExecutionGate;
        explicit Lease(ControlExecutionGate *owner) : owner_(owner) {}
        void reset() {
            if (!owner_) return;
            std::lock_guard<std::mutex> lock(owner_->mutex_);
            if (--owner_->active_ == 0) owner_->drained_.notify_all();
            owner_ = nullptr;
        }
        ControlExecutionGate *owner_ = nullptr;
    };
    std::optional<Generation> admit() const {
        const auto value = generation_.load();
        return allowed(value) ? std::optional<Generation>{value} : std::nullopt;
    }
    bool allowed(Generation value) const { return value != 0 && !paused_.load() && generation_.load() == value; }
    Lease enter(Generation value) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!allowed(value)) return {};
        ++active_; return Lease(this);
    }
    // Caller must not hold an execution lease or a lock needed by executing
    // workers. Persist the pause intent before calling this during installation.
    void pause() {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!paused_.exchange(true)) generation_.fetch_add(1);
        drained_.wait(lock, [&] { return active_ == 0; });
    }
    bool fenced() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return paused_.load() && active_ == 0;
    }
    bool paused() const { return paused_.load(); }
    void resume() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!paused_.load()) return;
        if (active_ != 0) throw std::runtime_error("Control execution is still draining.");
        paused_ = false;
    }
private:
    mutable std::mutex mutex_;
    std::condition_variable drained_;
    std::atomic<bool> paused_{false};
    std::atomic<Generation> generation_{1};
    std::uint64_t active_ = 0;
};
