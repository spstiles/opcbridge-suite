#pragma once
#include "native_http.h"

namespace opcbridge::redundancy {
inline std::string replacementHmiId(const std::string &id)
{
    if (!std::regex_match(id, std::regex("[0-9a-f]{32}"))) throw std::invalid_argument("Invalid replacement operation.");
    return id.substr(0, 8) + "-" + id.substr(8, 4) + "-" + id.substr(12, 4) + "-" + id.substr(16, 4) + "-" + id.substr(20);
}

// One bounded, restartable step per call. The source collection remains locked
// after copying; final replacement admission must release it explicitly.
class ReplacementHmiRestore {
public:
    using Call = std::function<Json(const std::string &, const Json &)>;
    ReplacementHmiRestore(fs::path journal, Call source, Call target)
        : journal_(std::move(journal)), source_(std::move(source)), target_(std::move(target)) {}
    Json step(const std::string &operation)
    {
        const auto id = replacementHmiId(operation);
        Json state = fs::exists(journal_) ? readJson(journal_) : Json{{"operation_id", operation}, {"phase", "snapshot"}};
        if (state.at("operation_id") != operation) throw std::invalid_argument("Another replacement owns HMI restoration state.");
        const auto phase = state.at("phase").get<std::string>();
        if (phase == "snapshot") {
            // Persist the intent before taking a durable lock, so a lost reply
            // or process restart can always recover that same operation.
            save(state);
            state["manifest"] = collection(source_("snapshot-lock", {{"id", id}}));
            state["expected"] = target_("catalog", nullptr).at("revision");
            state["phase"] = "prepare";
        } else {
            const auto &manifest = state.at("manifest");
            // Reacquisition also detects out-of-band source file changes.
            if (collection(source_("snapshot-lock", {{"id", id}})) != manifest) throw std::runtime_error("The replacement HMI source changed.");
            if (phase == "prepare") {
                target_("prepare", {{"id", id}, {"expected", state.at("expected")}, {"manifest", {{"files", manifest.at("files")}, {"startup", manifest.at("startup")}}}});
                state["copied"] = 0; state["phase"] = "copy";
            } else if (phase == "copy") {
                const auto &files = manifest.at("files");
                const auto copied = state.at("copied").get<std::size_t>();
                if (copied > files.size()) throw std::runtime_error("Invalid HMI restoration progress.");
                if (copied < files.size()) {
                    auto file = files.begin(); std::advance(file, copied);
                    const auto content = source_("file?path=" + urlEncode(file.key()) + "&digest=" + file.value().get<std::string>(), nullptr);
                    if (content.at("digest") != file.value()) throw std::runtime_error("The replacement HMI file revision changed.");
                    target_("stage", {{"id", id}, {"path", file.key()}, {"digest", file.value()}, {"data", content.at("data")}});
                    state["copied"] = copied + 1;
                } else state["phase"] = "seal";
            } else if (phase == "seal") {
                target_("seal", {{"id", id}}); state["phase"] = "install";
            } else if (phase == "install") {
                if (target_("install", {{"id", id}}).at("revision") != manifest.at("revision")) throw std::runtime_error("The restored HMI collection did not verify.");
                state["phase"] = "finish";
            } else if (phase == "finish") {
                target_("finish", {{"id", id}}); state["phase"] = "release";
            } else if (phase == "release") {
                target_("release", {{"id", id}}); state["phase"] = "verify";
            } else if (phase == "verify" || phase == "verified") {
                if (collection(target_("catalog", nullptr)) != manifest) throw std::runtime_error("The restored HMI collection changed before admission.");
                state["phase"] = "verified";
            } else throw std::runtime_error("Invalid HMI restoration phase.");
        }
        save(state);
        return {{"ok", true}, {"ready", state.at("phase") == "verified"}, {"phase", state.at("phase")},
            {"copied", state.value("copied", std::size_t{0})}, {"total", state.at("manifest").at("files").size()}, {"revision", state.at("manifest").at("revision")}};
    }
private:
    static Json collection(const Json &value) { return {{"files", value.at("files")}, {"startup", value.at("startup")}, {"revision", value.at("revision")}}; }
    void save(const Json &state) const { fs::create_directories(journal_.parent_path()); writeJson(journal_, state); syncDirectory(journal_.parent_path()); }
    fs::path journal_;
    Call source_, target_;
};
} // namespace opcbridge::redundancy
