"""Named video setups that the drive smoke and the soak stages can qualify.

A setup fixes what the receiver offers the phone and the path the display runs.
``default`` launches both programs with no video flag at all. Any other setup
adds its flags to both commands, and a run counts for it only with evidence that
the phone negotiated the setup's profile, and no other, and that every presented
frame came through its path.

The drive smoke and the stage must name the same setup: a smoke of one never
admits a stage of another (docs/qualification/wired-perf-runbook.md).
"""

from __future__ import annotations

from dataclasses import dataclass


@dataclass(frozen=True)
class VideoSetup:
    name: str
    profile: str  # WIDTHxHEIGHT@FPS:CODEC, what the phone must negotiate
    offer: str | None = None  # --video-profiles of both programs
    video_path: str | None = None  # --video-path of the display
    exact: bool = False  # receiver --exact-video-profiles (no fallback profile appended)

    @property
    def receiver_flags(self) -> list[str]:
        if not self.offer:
            return []
        return ["--video-profiles", self.offer, *(["--exact-video-profiles"] if self.exact else [])]

    @property
    def display_flags(self) -> list[str]:
        offer = ["--video-profiles", self.offer] if self.offer else []
        return ([f"--video-path={self.video_path}"] if self.video_path else []) + offer


DEFAULT = "default"
SETUPS = {setup.name: setup for setup in (
    VideoSetup(DEFAULT, "1280x720@30:h264"),
    # The owner's `automatic` choice for v1.0 (#186): zero copy at 1080p60. The
    # explicit path never falls back, so a decoder that cannot run ends the run.
    VideoSetup("gpu-1080p60", "1920x1080@60:h264", offer="1920x1080@60:h264",
               video_path="gpu_zero_copy"),
)}


# Explicit comparison paths never inherit the automatic path or a fallback offer.
LIVE_PROFILES = {"720p30": "1280x720@30:h264", "1080p30": "1920x1080@30:h264",
                 "1080p60": "1920x1080@60:h264"}
for row, profile in LIVE_PROFILES.items():
    for path in ("software", "nvdec_cpu", "gpu_upload", "gpu_zero_copy"):
        name = f"{row}-{path}"
        SETUPS[name] = VideoSetup(name, profile, offer=profile, video_path=path, exact=True)


def profile_name(event: dict) -> str:
    """The profile of a receiver ``video_profile`` record, as the setups spell it."""
    return f"{event.get('width')}x{event.get('height')}@{event.get('fps')}:{event.get('codec')}"


class Evidence:
    """What a run's two logs say about its video setup."""

    def __init__(self) -> None:
        self.profiles: set[str] = set()
        self.paths: set[str] = set()

    def observe(self, event: dict) -> None:
        kind = event.get("event")
        if kind == "video_profile":
            self.profiles.add(profile_name(event))
        elif kind == "video_presented":
            self.paths.add(str(event.get("video_path")))

    def record(self, name: str) -> dict:
        return {"name": name, "negotiated_profiles": sorted(self.profiles),
                "presented_paths": sorted(self.paths)}


def normalized(record: object) -> dict:
    """``record`` in the shape the result schemas accept, whatever it was."""
    raw = record if isinstance(record, dict) else {}

    def names(key: str) -> list[str]:
        values = raw.get(key)
        return [str(value) for value in values] if isinstance(values, list) else []
    return {"name": raw["name"] if isinstance(raw.get("name"), str) else "unknown",
            "negotiated_profiles": names("negotiated_profiles"),
            "presented_paths": names("presented_paths")}


def gap(record: object, name: str) -> str | None:
    """Why ``record`` does not prove a run of setup ``name``; None when it does."""
    setup = SETUPS.get(name)
    if setup is None:
        return "unknown"
    seen = normalized(record)
    if seen["name"] != name:
        return "missing" if record is None else "mismatch"
    if seen["negotiated_profiles"] != [setup.profile]:
        return "profile"
    if setup.video_path is not None and seen["presented_paths"] != [setup.video_path]:
        return "path"
    return None


if __name__ == "__main__":
    import sys
    sys.exit(0 if sys.argv[1:] and sys.argv[1] in SETUPS else 2)
