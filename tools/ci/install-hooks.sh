#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

hooks=tools/ci/hooks
if (( $# > 1 )) || [[ $# == 1 && $1 != --uninstall ]]; then
    echo "Usage: $0 [--uninstall]" >&2
    exit 2
fi

current=$(git config --local --get core.hooksPath || true)
if [[ -n $current && $current != "$hooks" ]]; then
    echo "Leaving existing local core.hooksPath unchanged: $current" >&2
    exit 1
fi

if (( $# )); then
    if [[ $current == "$hooks" ]]; then
        git config --local --unset core.hooksPath
    fi
else
    git config --local core.hooksPath "$hooks"
fi
