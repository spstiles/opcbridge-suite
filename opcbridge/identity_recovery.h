#pragma once
#include "workspace_prepared_store.h"
#include "identity_recovery_source.h"
#include <nlohmann/json.hpp>
#include <fstream>
#include <functional>

// Private, durable identity transitions. Source promotion copies the currently
// active directory before switching modes, so the old local directory can never
// briefly become active. Original node-local files remain in the journal.
class IdentityRecoveryStore {
public:
    using Json = nlohmann::json;
    explicit IdentityRecoveryStore(std::filesystem::path root, std::function<void(const std::string &)> checkpoint = {}) : root_(std::move(root)), checkpoint_(std::move(checkpoint)) {}
    static void validate(const Json &directory) {
        if (!directory.is_object() || !directory.contains("timeoutMinutes") || !directory.at("timeoutMinutes").is_number_integer() ||
            !directory.at("groups").is_array() || !directory.at("users").is_array() || directory.at("users").empty() || directory.dump().size() > 4 * 1024 * 1024)
            throw std::invalid_argument("Invalid recovery account directory.");
        for (const auto &user : directory.at("users")) {
            if (user.at("username").get<std::string>().empty() || user.at("groups").empty() || user.at("kdf").at("algo") != "pbkdf2-sha256" ||
                user.at("kdf").at("saltB64").get<std::string>().empty() || user.at("kdf").at("hashB64").get<std::string>().empty())
                throw std::invalid_argument("Incomplete recovery account directory.");
        }
    }
    static void atomic(const std::filesystem::path &file, const std::string &text) {
        const auto parent = file.parent_path();
        if (std::filesystem::is_symlink(parent) || std::filesystem::is_symlink(file)) throw std::runtime_error("Linked identity recovery paths are not supported.");
        std::vector<char> temporary; const auto pattern = (parent / ".identity-XXXXXX").string();
        temporary.assign(pattern.begin(), pattern.end()); temporary.push_back('\0');
        const auto fd = mkostemp(temporary.data(), O_CLOEXEC);
        if (fd < 0) throw std::runtime_error("Could not prepare the private identity file.");
        std::size_t offset = 0;
        while (offset < text.size()) {
            const auto count = write(fd, text.data() + offset, text.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) break;
            offset += static_cast<std::size_t>(count);
        }
        const bool flushed = offset == text.size() && fsync(fd) == 0;
        const bool closed = close(fd) == 0;
        if (!flushed || !closed || rename(temporary.data(), file.c_str()) != 0) {
            unlink(temporary.data()); throw std::runtime_error("Could not persist the private identity file.");
        }
        WorkspacePreparedStore::syncDirectory(parent);
    }
    void install(const std::string &id, const Json &directory, bool source, const std::string &sourceMember,
                 const std::string &sourceUrl, const std::string &sourceName, const Json &currentlyActive) const {
        if (!std::regex_match(id, std::regex("[a-f0-9]{32}")) || (sourceMember != "peer1" && sourceMember != "peer2"))
            throw std::invalid_argument("Invalid identity recovery operation.");
        validate(directory);
        const auto folder = root_ / ".identity-recovery", journal = folder / (id + ".json");
        if (std::filesystem::is_symlink(folder)) throw std::runtime_error("Linked identity recovery storage is not supported.");
        std::filesystem::create_directories(folder);
        struct stat permissions{};
        if (lstat(folder.c_str(), &permissions) || permissions.st_uid != geteuid() || !S_ISDIR(permissions.st_mode) || chmod(folder.c_str(), 0700))
            throw std::runtime_error("Could not protect identity recovery storage.");
        const auto read = [](const std::filesystem::path &file) -> Json {
            if (!std::filesystem::exists(file)) return nullptr;
            if (std::filesystem::is_symlink(file)) throw std::runtime_error("Linked identity files are not supported.");
            std::ifstream input(file);
            if (!input) throw std::runtime_error("The original identity file could not be preserved.");
            return std::string(std::istreambuf_iterator<char>(input), {});
        };
        Json state;
        if (std::filesystem::exists(journal)) {
            state = Json::parse(read(journal).get<std::string>());
            if (state.at("source") != source || state.at("source_member") != sourceMember) throw std::runtime_error("Identity recovery belongs to another source.");
        } else {
            state = {{"source", source}, {"source_member", sourceMember}, {"directory", directory}, {"phase", "prepared"},
                {"before_local", read(root_ / "passwords.jsonc")}, {"before_cache", read(root_ / "passwords.central.jsonc")}, {"before_identity", read(root_ / "identity.json")}};
            atomic(journal, state.dump());
        }
        Json identity = Json::object();
        if (std::filesystem::exists(root_ / "identity.json")) identity = Json::parse(read(root_ / "identity.json").get<std::string>());
        const bool alreadySource = source && identity.value("recovery_operation", "") == id && identity.value("mode", "") == "local";
        const bool alreadyTarget = !source && identity.value("recovery_operation", "") == id && identity.value("mode", "") == "central";
        if (source && !alreadySource) {
            if (state.at("directory") != directory || directory != currentlyActive) throw std::runtime_error("The cached account directory changed during recovery.");
            atomic(root_ / "passwords.jsonc", directory.dump(2));
        } else if (!source && (!alreadyTarget || !std::filesystem::exists(root_ / "passwords.central.jsonc") || directory != currentlyActive)) atomic(root_ / "passwords.central.jsonc", directory.dump(2));
        if (checkpoint_) checkpoint_("directory");
        if (!alreadySource) {
            identity = {{"mode", source ? "local" : "central"}, {"transport", "redundancy"}, {"recovery_operation", id},
                {"source_member", sourceMember}, {"central_url", source ? "" : sourceUrl}, {"central_name", source ? "" : sourceName},
                {"revision", 0}, {"last_sync_ms", 0}, {"last_error", ""}};
            atomic(root_ / "identity.json", identity.dump(2));
        }
        if (checkpoint_) checkpoint_("identity");
        if (state.value("phase", "") != "applied") { state["phase"] = "applied"; atomic(journal, state.dump()); }
    }
private:
    std::filesystem::path root_;
    std::function<void(const std::string &)> checkpoint_;
};
