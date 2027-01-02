#pragma once
#include "../redundancy/native_common.h"

// Two-file Flow saves have one durable decision. A restart completes a committed
// save or restores its originals before any runtime starts.
class FlowSaveStore {
    using Json = opcbridge::redundancy::Json;
    using Path = std::filesystem::path;
public:
    FlowSaveStore(Path drafts, Path deployed, Path journal) : drafts_(std::move(drafts)), deployed_(std::move(deployed)), journal_(std::move(journal)) {}
    void recover() {
        if (!std::filesystem::exists(journal_)) return;
        const auto state = opcbridge::redundancy::readJson(journal_);
        if (state.at("version") != 1 || (state.at("phase") != "preparing" && state.at("phase") != "committed")) throw std::runtime_error("Invalid Flow save recovery record.");
        const auto &files = state.at(state.at("phase") == "committed" ? "next" : "original");
        write(files); std::filesystem::remove(journal_);
    }
    void save(const Json &original, const Json &next) {
        recover();
        if (!journal_.parent_path().empty()) std::filesystem::create_directories(journal_.parent_path());
        Json state{{"version", 1}, {"phase", "preparing"}, {"original", original}, {"next", next}};
        opcbridge::redundancy::writeJson(journal_, state);
        try { write(next); }
        catch (...) { recover(); throw; }
        state["phase"] = "committed";
        try { opcbridge::redundancy::writeJson(journal_, state); }
        catch (...) { recover(); throw; }
        // Once committed, cleanup failure must not turn a successful disk save
        // into a failed editor operation. Startup can finish that cleanup.
        std::error_code error; std::filesystem::remove(journal_, error);
    }
private:
    void write(const Json &value) {
        if (!value.at("drafts").is_array() || !value.at("deployed").is_array()) throw std::runtime_error("Invalid Flow save collections.");
        for (const auto &path : {drafts_, deployed_}) if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path());
        opcbridge::redundancy::writeJson(drafts_, {{"flows", value.at("drafts")}});
        opcbridge::redundancy::writeJson(deployed_, {{"flows", value.at("deployed")}});
    }
    Path drafts_, deployed_, journal_;
};
