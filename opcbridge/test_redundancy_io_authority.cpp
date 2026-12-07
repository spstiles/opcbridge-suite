#include "redundancy_io_authority.h"

#include <cassert>
#include <iostream>

int main()
{
    RedundancyIoAuthority authority;
    assert(!authority.admit(0));
    assert(!authority.confirm(0, 100, 0));
    assert(!authority.confirm(1, 100, 100));
    assert(authority.confirm(1, 100, 0));

    const auto queuedWrite = authority.admit(20);
    assert(queuedWrite && authority.canDispatch(*queuedWrite, 99));
    assert(authority.confirm(1, 120, 90));
    assert(!authority.confirm(1, 110, 95));
    assert(authority.canDispatch(*queuedWrite, 119));
    assert(!authority.canDispatch(*queuedWrite, 120));
    assert(!authority.admit(120));
    assert(!authority.confirm(1, 200, 121));

    assert(authority.confirm(2, 220, 121));
    const auto nextWrite = authority.admit(122);
    assert(nextWrite && authority.canDispatch(*nextWrite, 122));
    assert(!authority.canDispatch(*queuedWrite, 122));

    // Late revocation for an old grant cannot disable the current one.
    authority.revoke(1);
    assert(authority.canDispatch(*nextWrite, 123));
    authority.revoke(2);
    assert(!authority.canDispatch(*nextWrite, 124));
    assert(!authority.confirm(2, 250, 124));

    // Revocation may arrive before a delayed grant.
    authority.revoke(3);
    assert(!authority.confirm(3, 250, 125));
    assert(authority.confirm(4, 250, 125));
    assert(authority.admit(126));
    assert(!authority.canDispatch(*nextWrite, 126));

    std::cout << "PLC dispatch authority defaults to denied and rejects stale queued requests.\n";
}
