#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run inside a private dbus-run-session. No physical devices or desktop sockets.
set -eu
root=$(mktemp -d /tmp/aa-phone.XXXXXXXX)
pids=()
cleanup() {
    for pid in "${pids[@]}"; do kill "$pid" 2>/dev/null || true; done
    wait
    rm -rf "$root"
}
trap cleanup EXIT
export GIO_USE_VFS=local HOME=$root/home
export XDG_RUNTIME_DIR=$root XDG_CONFIG_HOME=$root/config XDG_STATE_HOME=$root/state
export PIPEWIRE_RUNTIME_DIR=$root PIPEWIRE_REMOTE=pipewire-0
export PULSE_SERVER=unix:$root/pulse/native PULSE_SINK=scripted
unset PIPEWIRE_CONFIG_DIR PIPEWIRE_CONFIG_NAME WIREPLUMBER_CONFIG_DIR
wp=$XDG_CONFIG_HOME/wireplumber
mkdir -p "$HOME" "$wp/main.lua.d" "$wp/wireplumber.conf.d"
if [[ -f /usr/share/wireplumber/main.lua.d/90-enable-all.lua ]]; then
    sed '/monitor.enable()/d' /usr/share/wireplumber/main.lua.d/90-enable-all.lua > "$wp/main.lua.d/90-enable-all.lua"
    sed '/name = bluetooth.lua/d' /usr/share/wireplumber/wireplumber.conf > "$wp/wireplumber.conf"
else
    cat > "$wp/wireplumber.conf.d/disable-hardware.conf" <<'CONF'
wireplumber.profiles = {
  main = {
    monitor.alsa = disabled
    monitor.bluez = disabled
    monitor.bluez-midi = disabled
    monitor.v4l2 = disabled
    monitor.libcamera = disabled
  }
}
CONF
fi
for daemon in pipewire wireplumber pipewire-pulse; do
    "$daemon" >"$root/$daemon.log" 2>&1 &
    pids+=("$!")
done
for _ in {1..100}; do
    if pactl info >/dev/null 2>&1; then break; fi
    sleep .05
done
pactl load-module module-null-sink sink_name=scripted >/dev/null
"$@"
