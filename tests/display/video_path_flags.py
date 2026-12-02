# SPDX-License-Identifier: GPL-3.0-or-later
import os
import subprocess
import sys


def check(*opts, status, message=None, **env):
    proc = subprocess.run([sys.argv[1], *opts, "--check-pipeline"], text=True,
                          capture_output=True, timeout=15, env={**os.environ, **env})
    assert proc.returncode == status, proc
    if message:
        assert message in proc.stderr, proc


check("--video-path=software", status=0)
check("--video-path", "software", "--decoder-backend", "software", status=0)
check("--video-path=automatic", "--decoder-backend", "automatic", status=0)
check("--decoder-backend", "software", "--video-path=nvdec_cpu", status=2, message="conflicting")
check("--video-path=gpu_upload", "--decoder-backend", "software", status=2, message="conflicting")
check("--video-path=software", "--decoder-backend", "nvidia", status=2, message="conflicting")
check("--decoder-backend", "nvidia", "--decoder", "software", "--video-path=software",
      status=2, message="conflicting")
check("--video-path=unknown", status=2, message="invalid")
for path in ("gpu_zero_copy", "gpu_blit"):
    check(f"--video-path={path}", status=2, message=f"{path} is not implemented")
check("--video-path=gpu_upload", "--decoder-backend", "nvidia", status=2,
      message="OpenGL RHI", QSG_RHI_BACKEND="vulkan")
check("--video-path=gpu_upload", status=2, message="OpenGL RHI", QT_QUICK_BACKEND="software")
