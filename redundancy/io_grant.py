"""Publish the local PLC I/O grant for the opt-in Linux redundancy lab."""

import fcntl
import os
import re
import stat
from pathlib import Path
import tempfile
import time


GRANT_MS = 4000


def boot_ms():
    return time.clock_gettime_ns(time.CLOCK_BOOTTIME) // 1_000_000


class IoGrant:
    def __init__(self, path):
        if os.geteuid() != 0 or not path.is_absolute():
            raise ValueError("A PLC I/O grant needs sudo and an absolute file path.")
        parent = path.parent.stat()
        if parent.st_uid != 0 or parent.st_mode & 0o022:
            raise ValueError("The grant directory must be root-owned and writable only by root.")
        self.path = path
        self.lock = os.fdopen(os.open(str(path) + ".lock", os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600), "r+")
        try:
            fcntl.flock(self.lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as error:
            self.lock.close()
            raise ValueError("Another role process is publishing this PLC I/O grant.") from error
        self.boot_id = Path("/proc/sys/kernel/random/boot_id").read_text().strip()
        self.expires = 0
        try:
            info = path.lstat()
        except FileNotFoundError:
            pass
        else:
            if (not stat.S_ISREG(info.st_mode) or info.st_uid != 0 or info.st_size > 160
                    or not re.fullmatch(r"[a-f0-9-]{36} [0-9]+ [0-9]+\n", path.read_text())):
                raise ValueError("The authority path already contains a file that is not a lab grant.")
        self.withdraw()

    def publish(self, revision, lease_deadline_ms):
        now = boot_ms()
        if self.expires and (now >= self.expires or not self.path.is_file()):
            raise ConnectionError("The local PLC I/O grant elapsed; a new role is required.")
        expires = min(now + GRANT_MS, lease_deadline_ms)
        if expires <= now:
            raise ConnectionError("Too little lease time remains for a PLC I/O grant.")
        fd, temporary = tempfile.mkstemp(dir=self.path.parent)
        try:
            with os.fdopen(fd, "w", encoding="ascii") as stream:
                stream.write(f"{self.boot_id} {revision} {expires}\n")
                os.fchmod(stream.fileno(), 0o644)
            os.replace(temporary, self.path)
            self.expires = expires
        finally:
            Path(temporary).unlink(missing_ok=True)

    def withdraw(self):
        self.path.unlink(missing_ok=True)
        # The bridge can have cached the grant. Keep the cluster lease until
        # the deadline has passed, even after removing the local file.
        while (remaining := self.expires - boot_ms()) > 0:
            time.sleep(remaining / 1000)
        self.expires = 0
