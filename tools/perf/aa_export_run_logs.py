#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Receive a complete run's logs and acknowledge their durable publication."""
from __future__ import annotations

import os
import re
import subprocess
import sys
from pathlib import Path

FILE_HEADER = re.compile(rb"([a-zA-Z0-9_.-]+) ([0-9]+)\n")


def sync_directory(path: Path) -> None:
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def export(temporary: Path, destination: Path, sidecar: str, command: list[str]) -> int:
    # The launcher bounds this process and its ssh child with a single timeout.
    # Closing stdin without an acknowledgement tells the target to keep its logs.
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as ssh:
        try:
            header = ssh.stdout.readline(512)
            if not header:
                return ssh.wait() or 1
            if header == b"end\n":
                return 44
            has_receiver = False
            while header != b"end\n":
                match = FILE_HEADER.fullmatch(header)
                if not match or match[1] in (b".", b".."):
                    raise ValueError("invalid or incomplete run log header")
                name = match[1].decode("ascii")
                remaining = int(match[2])
                with (temporary / name).open("xb") as log:
                    while remaining:
                        block = ssh.stdout.read(min(remaining, 1024 * 1024))
                        if not block:
                            raise OSError(f"incomplete run log {name}")
                        log.write(block)
                        remaining -= len(block)
                    if ssh.stdout.read(1) != b"\n":
                        raise OSError(f"missing end marker for {name}")
                    log.flush()
                    os.fsync(log.fileno())
                has_receiver = has_receiver or name == "receiver.log"
                header = ssh.stdout.readline(512)
            sync_directory(temporary)
            temporary.replace(destination)
            if sidecar and has_receiver:
                os.link(destination / "receiver.log", sidecar)
            sync_directory(destination.parent)
            if not has_receiver:
                return 44
            os.write(ssh.stdin.fileno(), b"saved\n")
        except (OSError, ValueError) as error:
            print(f"run log export: {error}", file=sys.stderr)
            return 1
        finally:
            ssh.stdin.close()
        return ssh.wait()


if __name__ == "__main__":
    sys.exit(export(Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3], sys.argv[4:]))
