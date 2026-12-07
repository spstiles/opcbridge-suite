#pragma once

#include "redundancy_io_authority.h"

#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

// The lab role process publishes a short, root-owned grant on this host.
// Only the absolute boot-time deadline can authorize dispatch.
class RedundancyIoAuthorityFile {
public:
    using Ticket = RedundancyIoAuthority::Ticket;

    explicit RedundancyIoAuthorityFile(const char *path) : path_(path ? path : "")
    {
        std::ifstream bootId("/proc/sys/kernel/random/boot_id");
        bootId >> bootId_;
    }

    bool enabled() const { return !path_.empty(); }

    std::optional<Ticket> admit()
    {
        const auto now = bootMilliseconds();
        if (!now) return std::nullopt;
        refresh(*now);
        return authority_.admit(*now);
    }

    bool canDispatch(Ticket ticket)
    {
        const auto now = bootMilliseconds();
        if (!now) return false;
        refresh(*now);
        return authority_.canDispatch(ticket, *now);
    }

private:
    static std::optional<std::uint64_t> bootMilliseconds()
    {
        timespec time{};
        if (clock_gettime(CLOCK_BOOTTIME, &time) != 0) return std::nullopt;
        return std::uint64_t(time.tv_sec) * 1000 + std::uint64_t(time.tv_nsec) / 1000000;
    }

    void refresh(std::uint64_t now)
    {
        std::lock_guard<std::mutex> lock(refreshMutex_);
        if (nextRefresh_ > now) return;
        nextRefresh_ = now + 50;

        std::uint64_t revision = 0;
        std::uint64_t expires = 0;
        if (readGrant(revision, expires) && expires > now && expires - now <= 4000) {
            if (authority_.confirm(revision, expires, now)) acceptedRevision_ = revision;
        } else {
            authority_.revoke(acceptedRevision_);
        }
    }

    bool readGrant(std::uint64_t &revision, std::uint64_t &expires) const
    {
        if (bootId_.empty()) return false;
        const int fd = open(path_.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return false;
        struct stat info{};
        char buffer[160];
        ssize_t length = -1;
        if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) &&
            info.st_uid == 0 && (info.st_mode & (S_IWGRP | S_IWOTH)) == 0 &&
            info.st_size > 0 && info.st_size < static_cast<off_t>(sizeof(buffer))) {
            length = read(fd, buffer, sizeof(buffer));
        }
        close(fd);
        if (length <= 0 || length >= static_cast<ssize_t>(sizeof(buffer))) return false;
        std::istringstream input(std::string(buffer, static_cast<std::size_t>(length)));
        std::string bootId;
        std::string extra;
        return (input >> bootId >> revision >> expires) && bootId == bootId_ && !(input >> extra);
    }

    const std::string path_;
    std::string bootId_;
    std::mutex refreshMutex_;
    std::uint64_t nextRefresh_ = 0;
    std::uint64_t acceptedRevision_ = 0;
    RedundancyIoAuthority authority_;
};
