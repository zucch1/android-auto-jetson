#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build the #85 layout probe with the product's platform fingerprint collector.
#   build-probe.sh OUTDIR                 build gpu-layout-probe (needs EGL/GLES headers and libs)
#   build-probe.sh --self-test OUTDIR     build and run the pure-helper self-test (any host)
#   build-probe.sh --compile-only OUTDIR  build the probe if EGL/GLES are installed, else exit 77
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
root="$here/../.."
mode=probe
case "${1:-}" in
    --self-test) mode=selftest; shift ;;
    --compile-only) mode=compile; shift ;;
esac
out=${1:?usage: build-probe.sh [--self-test|--compile-only] OUTDIR}
mkdir -p "$out"
cxx=${CXX:-c++}
flags=(-std=c++20 -O2 -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror -I "$root/include")
fingerprint_sources=("$root"/src/consumer/gpu/{PlatformProbe,LayoutAllowlist,FrameDescriptor}.cpp)

if [ "$mode" = selftest ]; then
    "$cxx" "${flags[@]}" "$here/selftest.cpp" "${fingerprint_sources[@]}" -o "$out/gpu-layout-probe-selftest"
    exec "$out/gpu-layout-probe-selftest"
fi

if ! printf '#include <EGL/egl.h>\n#include <EGL/eglext.h>\n#include <GLES2/gl2.h>\n#include <GLES2/gl2ext.h>\n#include <linux/videodev2.h>\n' \
        | "$cxx" -x c++ -fsyntax-only - 2>/dev/null; then
    echo "gpu-layout-probe: EGL/GLES (Khronos) or V4L2 UAPI headers are missing (packages: libegl-dev libgles-dev linux-libc-dev)" >&2
    [ "$mode" = compile ] && exit 77
    exit 1
fi
if ! "$cxx" "${flags[@]}" "$here/probe.cpp" "${fingerprint_sources[@]}" \
        -o "$out/gpu-layout-probe" -lEGL -lGLESv2 -ldl; then
    if [ "$mode" = compile ] && ! printf 'int main(){}\n' | "$cxx" -x c++ - -o /dev/null -lEGL -lGLESv2 2>/dev/null; then
        echo "gpu-layout-probe: libEGL/libGLESv2 development libraries are missing; compile check skipped" >&2
        exit 77
    fi
    exit 1
fi
echo "built $out/gpu-layout-probe"
