"""Manage an expiring IPv4 address on an isolated Linux lab network."""

import ipaddress
import json
import os
import shutil
import subprocess
import time


ADDRESS_SECONDS = 4
ADDRESS_COMMAND_SECONDS = 1


class SharedIP:
    def __init__(self, address):
        if not hasattr(os, "geteuid") or os.geteuid() != 0:
            raise ValueError("The shared-IP lab requires Linux and sudo.")
        self.ip = shutil.which("ip")
        self.arping = shutil.which("arping")
        if not self.ip or not self.arping:
            raise ValueError("Install iproute2 and iputils-arping for shared-IP testing.")

        self.address = str(address)
        self.cidr = f"{address}/32"
        self.installed = False
        interfaces = json.loads(self.run(self.ip, "-j", "-4", "address", "show").stdout)
        attached = []
        for interface in interfaces:
            for entry in interface.get("addr_info", []):
                local = ipaddress.IPv4Interface(f"{entry['local']}/{entry['prefixlen']}")
                if local.ip == address:
                    raise ValueError("The shared IP is already configured locally.")
                if interface["ifname"] == "lo" or "UP" not in interface.get("flags", []):
                    continue
                if address in local.network and address not in (
                    local.network.network_address, local.network.broadcast_address
                ):
                    attached.append(interface["ifname"])
        if len(set(attached)) != 1:
            raise ValueError("The shared IP must be an unused address on one connected IPv4 subnet.")
        self.interface = attached[0]

    @staticmethod
    def run(*args):
        try:
            return subprocess.run(args, check=True, timeout=ADDRESS_COMMAND_SECONDS,
                                  capture_output=True, text=True)
        except subprocess.CalledProcessError as error:
            raise ConnectionError(error.stderr.strip() or str(error)) from error

    def refresh(self, lease_deadline):
        # Leave room for the command itself and for the kernel address lifetime.
        if lease_deadline - time.monotonic() <= ADDRESS_SECONDS + ADDRESS_COMMAND_SECONDS:
            raise ConnectionError("Too little lease time remains to publish the shared IP.")
        announce = not self.installed
        try:
            self.run(self.ip, "address", "replace" if self.installed else "add", self.cidr,
                     "dev", self.interface, "valid_lft", str(ADDRESS_SECONDS),
                     "preferred_lft", str(ADDRESS_SECONDS))
        except (subprocess.TimeoutExpired, KeyboardInterrupt):
            # The kernel may already have applied the request.
            self.installed = True
            raise
        self.installed = True
        if announce:
            try:
                self.run(self.arping, "-U", "-q", "-c", "1", "-w", "1",
                         "-I", self.interface, self.address)
            except (ConnectionError, subprocess.TimeoutExpired):
                # Some virtual networks suppress unsolicited ARP.
                pass

    def withdraw(self):
        if not self.installed:
            return True
        try:
            self.run(self.ip, "address", "del", self.cidr, "dev", self.interface)
        except (ConnectionError, subprocess.TimeoutExpired):
            # Let both the kernel address and the etcd lease expire.
            return False
        self.installed = False
        return True
