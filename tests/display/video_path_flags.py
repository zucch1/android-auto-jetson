# SPDX-License-Identifier: GPL-3.0-or-later
import json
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
check("--video-path=gpu_blit", status=2, message="gpu_blit is not implemented")
# Route A (#85 PR 4b): explicit only, and refused typed in this configuration
# (not_built without AA_ENABLE_GPU_V4L2; otherwise a runtime or layout cause).
check("--video-path=gpu_zero_copy", status=2, message="gpu_zero_copy: ")
check("--video-path=gpu_zero_copy", "--gpu-qualification-allowlist=/nonexistent", status=2,
      message="gpu_zero_copy: ")
check("--video-path=gpu_zero_copy", "--decoder-backend", "software", status=2, message="conflicting")
check("--video-path=gpu_zero_copy", status=2, message="OpenGL RHI", QT_QUICK_BACKEND="software")
check("--video-path=software", "--gpu-qualification-allowlist=x", status=2,
      message="needs --video-path=gpu_zero_copy")
check("--gpu-qualification-allowlist", "x", status=2, message="needs --video-path=gpu_zero_copy")
check("--video-path=gpu_upload", "--decoder-backend", "nvidia", status=2,
      message="OpenGL RHI", QSG_RHI_BACKEND="vulkan")
check("--video-path=gpu_upload", status=2, message="OpenGL RHI", QT_QUICK_BACKEND="software")


for path in ("software", "automatic"):
    proc = subprocess.run([sys.argv[1], f"--video-path={path}", "--test-only-control-stdin"],
                          input="quit\n", text=True, capture_output=True, timeout=15)
    assert proc.returncode == 0, proc
    assert any(json.loads(line).get("event") == "ready" for line in proc.stdout.splitlines()), proc
    assert "gpu_decoder_prewarm" not in proc.stdout + proc.stderr, proc
