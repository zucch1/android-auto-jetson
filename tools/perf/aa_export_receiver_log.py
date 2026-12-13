#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Receive a length-prefixed log and acknowledge only after durable publication."""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path


def export(temporary: Path, destination: Path, command: list[str]) -> int:
    # The launcher bounds this process and its ssh child with a single timeout.
    # Closing stdin without an acknowledgement tells the target to keep its logs.
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as ssh:
        try:
            size_line = ssh.stdout.readline(64)
            if not size_line:
                return ssh.wait() or 1
            if not size_line.endswith(b"\n") or not size_line[:-1].isdigit():
                raise ValueError("invalid receiver log length")
            remaining = int(size_line)
            with temporary.open("wb") as log:
                while remaining:
                    block = ssh.stdout.read(min(remaining, 1024 * 1024))
                    if not block:
                        raise OSError("incomplete receiver log")
                    log.write(block)
                    remaining -= len(block)
                if ssh.stdout.read(1) != b"\n":
                    raise OSError("missing receiver log end marker")
                log.flush()
                os.fsync(log.fileno())
            temporary.replace(destination)
            try:
                directory = os.open(destination.parent, os.O_RDONLY | os.O_DIRECTORY)
                try:
                    os.fsync(directory)
                finally:
                    os.close(directory)
            except OSError:
                destination.unlink()
                raise
            os.write(ssh.stdin.fileno(), b"saved\n")
        except (OSError, ValueError) as error:
            print(f"receiver log export: {error}", file=sys.stderr)
            return 1
        finally:
            ssh.stdin.close()
        return ssh.wait()


if __name__ == "__main__":
    sys.exit(export(Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3:]))
