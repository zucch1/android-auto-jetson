#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
for command in pipewire pipewire-pulse wireplumber pactl parec dbus-run-session; do
    if ! command -v "$command" >/dev/null; then
        echo "scripted_phone needs $command"
        exit 77
    fi
done
if ! "$1" -c 'import dbus'; then
    echo 'scripted_phone needs python3-dbus'
    exit 77
fi
here=$(dirname "$0")
exec dbus-run-session -- "$here/private_audio.sh" "$1" -B "$here/scripted_phone.py" "$2" "$3"
