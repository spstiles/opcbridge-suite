#pragma once

#include <cstdint>
#include <mutex>
#include <optional>

// A local admission check for PLC dispatch. The role controller supplies the
// revision and deadline from an already confirmed grant. Time values must use
// the same local boot-time clock, including time spent suspended.
class RedundancyIoAuthority {
public:
    using Revision = std::uint64_t;
    using Milliseconds = std::uint64_t;

    struct Ticket {
        Revision revision;
    };

    bool confirm(Revision revision, Milliseconds expiresAt, Milliseconds now)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (revision == 0 || revision < revision_ || expiresAt <= now) return false;

        if (revision == revision_) {
            // A lapsed or revoked grant cannot be reactivated by a delayed
            // confirmation. A new election revision is required.
            if (!validAt(now) || expiresAt < expiresAt_) return false;
        }

        revision_ = revision;
        expiresAt_ = expiresAt;
        return true;
    }

    void revoke(Revision revision)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (revision == 0 || revision < revision_) return;

        // Record the revocation even if the confirmation for this revision
        // hasn't reached this process yet.
        revision_ = revision;
        expiresAt_ = 0;
    }

    std::optional<Ticket> admit(Milliseconds now) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!validAt(now)) return std::nullopt;
        return Ticket{revision_};
    }

    bool canDispatch(Ticket ticket, Milliseconds now) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return ticket.revision == revision_ && validAt(now);
    }

private:
    bool validAt(Milliseconds now) const
    {
        return revision_ != 0 && now < expiresAt_;
    }

    mutable std::mutex mutex_;
    Revision revision_ = 0;
    Milliseconds expiresAt_ = 0;
};
