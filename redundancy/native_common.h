#pragma once

#include "workspace_plan.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <openssl/rand.h>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <thread>
#include <vector>

extern char **environ;
namespace opcbridge::redundancy {
namespace fs = std::filesystem;

inline std::string readText(const fs::path &path, std::size_t maximum = 16 * 1024 * 1024)
{
    const auto descriptor = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) throw std::runtime_error("Could not open " + path.filename().string());
    const auto closeDescriptor = [](int *fd) { close(*fd); delete fd; };
    std::unique_ptr<int, decltype(closeDescriptor)> owner(new int(descriptor), closeDescriptor);
    std::string result;
    char buffer[8192];
    for (;;) {
        const auto count = read(descriptor, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) throw std::runtime_error("Could not read " + path.filename().string());
        if (!count) break;
        if (result.size() + static_cast<std::size_t>(count) > maximum)
            throw std::runtime_error("File exceeds the size limit.");
        result.append(buffer, static_cast<std::size_t>(count));
    }
    return result;
}

inline std::string randomHex(std::size_t bytes)
{
    std::vector<unsigned char> raw(bytes);
    if (bytes > static_cast<std::size_t>(INT_MAX) || RAND_bytes(raw.data(), static_cast<int>(bytes)) != 1)
        throw std::runtime_error("Could not obtain secure random bytes.");
    std::string result;
    constexpr char digits[] = "0123456789abcdef";
    for (auto value : raw) { result += digits[value >> 4]; result += digits[value & 15]; }
    return result;
}

inline std::string sha256(const std::string &text)
{
    unsigned char digest[EVP_MAX_MD_SIZE]; unsigned int count = 0;
    if (EVP_Digest(text.data(), text.size(), digest, &count, EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("Could not compute content digest.");
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    for (unsigned int i = 0; i < count; ++i) { result += digits[digest[i] >> 4]; result += digits[digest[i] & 15]; }
    return result;
}

inline void syncDirectory(const fs::path &path)
{
    const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) throw std::runtime_error("Could not open configuration directory.");
    const int result = fsync(fd); close(fd);
    if (result) throw std::runtime_error("Could not persist configuration directory.");
}

inline void writeAtomic(const fs::path &path, const std::string &text, mode_t mode = 0600, uid_t owner = static_cast<uid_t>(-1), gid_t group = static_cast<gid_t>(-1))
{
    auto pattern = (path.parent_path() / ("." + path.filename().string() + ".XXXXXX")).string();
    std::vector<char> temporary(pattern.begin(), pattern.end()); temporary.push_back('\0');
    const int fd = mkstemp(temporary.data());
    if (fd < 0) throw std::runtime_error("Could not create configuration file.");
    bool closed = false;
    try {
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) ||
            ((owner != static_cast<uid_t>(-1) || group != static_cast<gid_t>(-1)) && fchown(fd, owner, group)) || fchmod(fd, mode)) throw std::runtime_error("Could not protect configuration file.");
        std::size_t offset = 0;
        while (offset < text.size()) {
            const auto count = write(fd, text.data() + offset, text.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw std::runtime_error("Could not write configuration file.");
            offset += static_cast<std::size_t>(count);
        }
        if (fsync(fd)) throw std::runtime_error("Could not persist configuration file.");
        if (close(fd)) { closed = true; throw std::runtime_error("Could not close configuration file."); }
        closed = true;
        if (rename(temporary.data(), path.c_str())) throw std::runtime_error("Could not replace configuration file.");
        syncDirectory(path.parent_path());
    } catch (...) { if (!closed) close(fd); unlink(temporary.data()); throw; }
}

inline void writeJson(const fs::path &path, const Json &value, mode_t mode = 0600)
{ writeAtomic(path, value.dump(2) + "\n", mode); }
inline Json readJson(const fs::path &path) { return Json::parse(readText(path)); }

struct CommandResult { int status; std::string output; };
inline CommandResult command(const std::vector<std::string> &arguments, const fs::path &directory = {},
                             const std::string &input = {}, std::chrono::milliseconds timeout = std::chrono::seconds(20))
{
    if (arguments.empty()) throw std::invalid_argument("No command supplied.");
    const auto closer = [](FILE *file) { if (file) fclose(file); };
    std::unique_ptr<FILE, decltype(closer)> in(tmpfile(), closer), out(tmpfile(), closer);
    if (!in || !out) throw std::runtime_error("Could not open command streams.");
    // Streams must not survive exec except for their explicit stdin/stdout descriptors.
    fcntl(fileno(in.get()), F_SETFD, FD_CLOEXEC); fcntl(fileno(out.get()), F_SETFD, FD_CLOEXEC);
    if (fwrite(input.data(), 1, input.size(), in.get()) != input.size() || fflush(in.get()) || fseek(in.get(), 0, SEEK_SET))
        throw std::runtime_error("Could not prepare command input.");
    std::vector<char *> argv;
    for (const auto &argument : arguments) argv.push_back(const_cast<char *>(argument.c_str()));
    argv.push_back(nullptr);
    const pid_t child = fork();
    if (child < 0) throw std::runtime_error("Could not start system command.");
    if (!child) {
        if ((!directory.empty() && chdir(directory.c_str())) || dup2(fileno(in.get()), STDIN_FILENO) < 0 ||
            dup2(fileno(out.get()), STDOUT_FILENO) < 0) _exit(126);
        const int errors = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (errors < 0 || dup2(errors, STDERR_FILENO) < 0) _exit(126);
        close(errors);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    int status = 0;
    for (;;) {
        const auto result = waitpid(child, &status, WNOHANG);
        if (result == child) break;
        if (result < 0 && errno == EINTR) continue;
        if (result < 0 || std::chrono::steady_clock::now() >= deadline) {
            kill(child, SIGKILL);
            while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
            throw std::runtime_error("System command did not finish.");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (fseek(out.get(), 0, SEEK_SET)) throw std::runtime_error("Could not read command response.");
    std::string output; char buffer[8192];
    while (const auto size = fread(buffer, 1, sizeof(buffer), out.get())) {
        if (output.size() + size > 16 * 1024 * 1024) throw std::runtime_error("Command response is too large.");
        output.append(buffer, size);
    }
    return {WIFEXITED(status) ? WEXITSTATUS(status) : 128, output};
}

inline std::string checkedCommand(const std::vector<std::string> &arguments, const fs::path &directory = {})
{
    const auto result = command(arguments, directory);
    if (result.status) throw std::runtime_error("System command failed: " + arguments.front());
    return result.output;
}

inline std::string ipv4(const std::string &value)
{
    in_addr address{};
    if (inet_pton(AF_INET, value.c_str(), &address) != 1) throw std::invalid_argument("Enter a valid IPv4 address.");
    char normalized[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, &address, normalized, sizeof(normalized))) throw std::invalid_argument("Invalid IPv4 address.");
    return normalized;
}
inline std::string peerHost(const std::string &url)
{
    if (url.rfind("https://", 0) != 0) throw std::invalid_argument("Invalid quorum member URL.");
    const auto colon = url.find(':', 8);
    if (colon == std::string::npos || url.substr(colon) != ":2380") throw std::invalid_argument("Invalid quorum member URL.");
    const auto host = ipv4(url.substr(8, colon - 8));
    if (url != "https://" + host + ":2380") throw std::invalid_argument("Invalid quorum member URL.");
    return host;
}
inline Json members(const Json &config)
{
    Json result = Json::object();
    std::istringstream input(config.at("initial-cluster").get<std::string>()); std::string entry;
    while (std::getline(input, entry, ',')) {
        const auto separator = entry.find('=');
        if (separator == std::string::npos || result.contains(entry.substr(0, separator)))
            throw std::invalid_argument("Invalid quorum membership.");
        result[entry.substr(0, separator)] = peerHost(entry.substr(separator + 1));
    }
    if (result.size() != 3 || !result.contains("peer1") || !result.contains("peer2") || !result.contains("witness"))
        throw std::invalid_argument("Three quorum members are required.");
    return result;
}
} // namespace opcbridge::redundancy
