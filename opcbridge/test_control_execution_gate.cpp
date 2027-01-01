#include "control_execution_gate.h"
#include <chrono>
#include <future>
#include <iostream>
#include <thread>

static void check(bool value) { if (!value) throw std::runtime_error("Control execution gate check failed"); }
int main() {
    try {
        ControlExecutionGate gate;
        const auto old = gate.admit(); check(old.has_value());
        auto inFlight = gate.enter(*old); check(bool(inFlight));
        auto paused = std::async(std::launch::async, [&] { gate.pause(); });
        struct DrainOnExit {
            ControlExecutionGate::Lease &lease;
            ~DrainOnExit() { lease = {}; }
        } cleanup{inFlight};
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!gate.paused() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        check(gate.paused() && !gate.fenced());
        check(!gate.admit() && !gate.allowed(*old) && !gate.enter(*old));
        check(paused.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);
        bool deniedResume = false;
        try { gate.resume(); } catch (const std::exception &) { deniedResume = true; }
        check(deniedResume);
        inFlight = {};
        check(paused.wait_for(std::chrono::seconds(2)) == std::future_status::ready); paused.get();
        check(gate.fenced()); gate.pause(); check(gate.fenced());
        gate.resume(); check(!gate.paused() && !gate.fenced());
        check(!gate.allowed(*old) && !gate.enter(*old));
        const auto fresh = gate.admit(); check(fresh && *fresh != *old);
        { auto lease = gate.enter(*fresh); check(bool(lease)); auto moved = std::move(lease); check(bool(moved) && !lease); }
        gate.pause(); check(gate.fenced()); gate.resume();
        check(!gate.allowed(*fresh));
        std::cout << "Execution draining, pause fencing, stale generations and resume checks passed\n";
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
