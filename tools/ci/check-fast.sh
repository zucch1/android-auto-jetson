#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/../.."

check() {
    local output
    if ! output=$("$@" 2>&1); then
        printf 'FAIL: %s\n%s\n' "$*" "$output" >&2
        exit 1
    fi
}

check python3 -B tools/contract/check_integration.py
check python3 -B -m unittest tests/contract/test_integration_contract.py
check python3 -B tools/ipc/dbus_contract.py check --xml docs/dbus/org.custom.AndroidAutoReceiver1.xml
check tools/provenance/check.sh
check python3 -B tools/deps/check_manifest.py --lock deps/manifest.lock
check python3 -B tools/protocol/protobuf_audit.py --check
check python3 -B tools/qualification/check_privacy.py docs/qualification
check python3 -B tests/architecture/boundary_scan.py .
echo 'PASS: all fast checks passed'
