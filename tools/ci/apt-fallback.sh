#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Source in a Bash step running with set -euo pipefail.

# A slow mirror can trickle for most of the job without ever timing out
# (Acquire::*::Timeout only catches a fully stalled connection), so every
# network phase (index update and package download) has a wall-clock
# bound, and the first failure or timeout switches once to the primary
# Ubuntu archive. Every download stays verified against the signed
# indexes. Healthy runs take ~20 s; the worst case is two updates plus
# two downloads, which must leave this job's timeout room to build.
# `--error-on=any` makes a failed index fetch fail the update (apt-get
# otherwise exits 0 on some fetch errors), and the final install uses
# `--no-download` so it cannot fetch outside the bounded phases.
apt_opts=(-o Acquire::Retries=5 -o Acquire::http::Timeout=30 -o Acquire::https::Timeout=30)
fell_back=0
apt_config_dir=${APT_CONFIG_DIR:-/etc/apt}

use_primary_archive() {
  echo "::warning::apt $1 exceeded its bound or failed; switching to archive.ubuntu.com"
  # GitHub's ubuntu-24.04 image points ubuntu.sources at
  # mirror+file:/etc/apt/apt-mirrors.txt, so replace the mirror list as
  # well as any direct *.archive.ubuntu.com URIs.
  if [ -f "$apt_config_dir/apt-mirrors.txt" ]; then
    echo 'http://archive.ubuntu.com/ubuntu/' | sudo tee "$apt_config_dir/apt-mirrors.txt" >/dev/null
  fi
  sudo sed -i -E 's#https?://[a-z0-9.-]*archive\.ubuntu\.com#http://archive.ubuntu.com#g' \
    "$apt_config_dir/sources.list.d/ubuntu.sources" 2>/dev/null || true
  fell_back=1
  sudo timeout "$APT_UPDATE_S" apt-get "${apt_opts[@]}" --error-on=any update
}

# The jobs install only Ubuntu packages. Third-party sources baked into
# the runner image (e.g. packages.microsoft.com) can fail the update under
# --error-on=any (a 403 seen on 2026-12-11) without being needed, so they
# are set aside first: apt ignores files that don't end in .list/.sources.
drop_third_party_sources() {
  local f
  for f in "$apt_config_dir"/sources.list.d/*.list "$apt_config_dir"/sources.list.d/*.sources; do
    [ -e "$f" ] || continue
    [ "${f##*/}" = ubuntu.sources ] && continue
    sudo mv "$f" "$f.disabled"
  done
}

apt_update() {
  drop_third_party_sources
  if ! sudo timeout "$APT_UPDATE_S" apt-get "${apt_opts[@]}" --error-on=any update; then
    use_primary_archive update
  fi
}

apt_get_install() {
  if ! sudo timeout "$APT_DL_S" apt-get "${apt_opts[@]}" --download-only install "$@"; then
    [ "$fell_back" = 1 ] && { echo "::error::apt download failed on archive.ubuntu.com too"; return 1; }
    use_primary_archive download
    sudo timeout "$APT_DL_S" apt-get "${apt_opts[@]}" --download-only install "$@"
  fi
  sudo apt-get "${apt_opts[@]}" --no-download install "$@"
}
