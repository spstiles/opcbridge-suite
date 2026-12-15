#pragma once

#include <nlohmann/json.hpp>

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <stdexcept>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

class WorkspacePreparedStore {
public:
    using Json = nlohmann::json;

    explicit WorkspacePreparedStore(const std::filesystem::path &root)
        : directory_(root / ".workspace-prepared") {}

    static bool validOperation(const std::string &operation) {
        static const std::regex format("[a-f0-9]{8}(-[a-f0-9]{4}){3}-[a-f0-9]{12}");
        return std::regex_match(operation, format);
    }

    Json load(const std::string &operation) const {
        requireOperation(operation);
        return readPrivateFile(directory_ / (operation + ".json"));
    }

    void beginInstall(const std::string &operation, const Json &candidate) const {
        if (load(operation) != candidate)
            throw std::invalid_argument("The committed Workspace does not match its prepared files.");
        const auto journal = directory_ / "installing.json";
        const auto file = directory_ / (operation + ".json");
        if (link(file.c_str(), journal.c_str()) != 0 &&
            (errno != EEXIST || readPrivateFile(journal) != candidate))
            throw std::runtime_error("Another Workspace installation needs recovery.");
        syncDirectory(directory_);
    }

    Json installing() const {
        const auto journal = directory_ / "installing.json";
        struct stat info{};
        if (lstat(journal.c_str(), &info) != 0 && errno == ENOENT) return nullptr;
        return readPrivateFile(journal);
    }

    void finishInstall() const {
        if (!std::filesystem::remove(directory_ / "installing.json"))
            throw std::runtime_error("The Workspace installation journal is missing.");
        syncDirectory(directory_);
    }

    static void syncDirectory(const std::filesystem::path &path) {
        const int descriptor = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (descriptor < 0) throw std::runtime_error("Could not open the Workspace directory.");
        const int result = fsync(descriptor);
        close(descriptor);
        if (result != 0) throw std::runtime_error("Could not flush the Workspace directory.");
    }

private:
    Json readPrivateFile(const std::filesystem::path &file) const {
        checkDirectory();
        struct stat info{};
        if (lstat(file.c_str(), &info) != 0 || !S_ISREG(info.st_mode) ||
            info.st_uid != geteuid() || (info.st_mode & 077) != 0)
            throw std::runtime_error("The prepared Workspace is unavailable.");
        std::ifstream input(file);
        return Json::parse(input);
    }

public:
    void save(const std::string &operation, const Json &candidate) const {
        requireOperation(operation);
        if (mkdir(directory_.c_str(), 0700) != 0 && errno != EEXIST)
            throw std::runtime_error("Could not create the prepared Workspace directory.");
        checkDirectory();
        const auto file = directory_ / (operation + ".json");
        const auto content = candidate.dump();
        const auto prefix = (directory_ / ".tmp-XXXXXX").string();
        std::vector<char> temporary(prefix.begin(), prefix.end());
        temporary.push_back('\0');
        const int descriptor = mkostemp(temporary.data(), O_CLOEXEC);
        if (descriptor < 0) throw std::runtime_error("Could not open the prepared Workspace file.");
        std::size_t offset = 0;
        while (offset < content.size()) {
            const auto count = write(descriptor, content.data() + offset, content.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) break;
            offset += static_cast<std::size_t>(count);
        }
        const bool synced = offset == content.size() && fsync(descriptor) == 0;
        const bool closed = close(descriptor) == 0;
        int error = EIO;
        if (synced && closed) error = link(temporary.data(), file.c_str()) == 0 ? 0 : errno;
        unlink(temporary.data());
        if (error == EEXIST) {
            if (load(operation) != candidate)
                throw std::invalid_argument("That operation ID already has a different prepared Workspace.");
        } else if (error) {
            throw std::runtime_error("Could not persist the prepared Workspace.");
        }
        syncDirectory(directory_);
        syncDirectory(directory_.parent_path());
    }

private:
    static void requireOperation(const std::string &operation) {
        if (!validOperation(operation)) throw std::invalid_argument("Invalid Workspace operation ID.");
    }

    void checkDirectory() const {
        struct stat info{};
        if (lstat(directory_.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) ||
            info.st_uid != geteuid() || (info.st_mode & 077) != 0)
            throw std::runtime_error("The prepared Workspace directory is unavailable or has unsafe permissions.");
    }

    std::filesystem::path directory_;
};
