#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""Checked schema rules for the D-Bus control contract (task 21).

The introspection XML is the contract authority; these tables are the
machine-readable checked schema it must match exactly: interface identity,
method and event signatures, the SemVer metadata and the
argument-type allowlist that keeps audio/video and every other high-rate
payload off the control surface.
"""
from __future__ import annotations

import re
from typing import Final

INTERFACE: Final[str] = "org.custom.AndroidAutoReceiver1"
OBJECT_PATH: Final[str] = "/org/custom/AndroidAutoReceiver"
SEMVER: Final[str] = "1.32.0"
SEMVER_ANNOTATION: Final[str] = "org.custom.AndroidAutoReceiver1.ContractSemVer"
INTERFACE_PREFIX: Final[str] = "org.custom.AndroidAutoReceiver"

# name -> (in signature, out signature)
METHODS: Final[dict[str, tuple[str, str]]] = {
    "RegisterConsumer": ("s", "t"),
    "UnregisterConsumer": ("", ""),
    "StartProjection": ("", ""),
    "StopProjection": ("", ""),
    "RequestAddPhone": ("", "t"),
    "ConfirmPhonePairing": ("t", ""),
    "CancelPhonePairing": ("t", ""),
    "ForgetPhone": ("t", ""),
    "GetState": ("", "st"),
    "GetCapabilities": ("", "a{ss}"),
    "SetDisplayViewport": ("uuu", ""),
    "Ping": ("", "t"),
    "GetPairingComparison": ("t", "a{ss}"),
    "RespondPairingComparison": ("ttb", ""),
    "GetPairingCandidate": ("t", "a{ss}"),
    "RequestIdrRecovery": ("", ""),
    "ListPhones": ("", "aa{ss}"),
    "GetPairingOutcome": ("t", "s"),
    "SetProjectionMode": ("s", ""),
    "SetTransportEnabled": ("sb", ""),
    "ListVideoOptions": ("", "aa{ss}"),
    "GetVideoSettings": ("", "a{ss}"),
    "SetVideoPath": ("s", ""),
    "SetVideoProfile": ("s", ""),
    "ReportVideoPath": ("tssb", ""),
    "SetContentMargins": ("uuuuuu", "s"),
    "GetContentMarginsStatus": ("", "a{ss}"),
    "GetDisplayDescription": ("", "a{ss}"),
    "SetDisplayDescription": ("a{ss}", ""),
    "GetExtendedCapabilities": ("", "a{ss}"),
    "SetDayNight": ("s", ""),
    "GetDayNight": ("", "a{ss}"),
    "ApplySettingsNow": ("", "s"),
    "GetApplyStatus": ("", "a{ss}"),
    "GetRuntimeSettings": ("", "aa{ss}"),
    "SetRuntimeSetting": ("ss", ""),
    "ResetRuntimeSetting": ("s", ""),
    "SetScreenVisible": ("b", ""),
    "SetLocationProvider": ("b", ""),
    "PushLocation": ("a{ss}", ""),
    "SetNavigationFocus": ("s", ""),
    "GetNavigationFocus": ("", "a{ss}"),
    "GetResources": ("", "a{ss}"),
    "GrantResource": ("tstta{ss}", "t"),
    "RefuseResource": ("tsts", ""),
    "RevokeResource": ("tstus", "a{ss}"),
    "GetGrant": ("tst", "a{ss}"),
    "ReleaseAll": ("tus", "a{ss}"),
    "ResumeGrants": ("tt", ""),
    "StartSession": ("tst", ""),
    "ListAttachedPhones": ("", "aa{ss}"),
    "ConfirmScreenRetired": ("ttt", ""),
    "AdoptBondedPhone": ("ss", "t"),
    "LookupPhone": ("ss", "t"),
    "ReportVideoSupport": ("ss", ""),
    "OpenAudio": ("tttuu", "huu"),
    "ConfirmAudioRetired": ("ttts", ""),
    "ReplyAudioFocus": ("tttttu", ""),
    "SetAudioFocus": ("tttu", ""),
}
# name -> full signal argument signature
SIGNALS: Final[dict[str, str]] = {
    "PairingRequest": "t",
    "PairingOpened": "t",
    "PairingClosed": "t",
    "StateChanged": "st",
    "DiagnosticEvent": "sst",
    "PairingCompleted": "ts",
    "ResourceChanged": "ttstss",
    "PhonesChanged": "",
    "AudioFocusRequested": "tttttus",
    "AudioStateChanged": "ttttss",
}
PROPERTIES: Final[dict[str, str]] = {"ContractSemVer": "s"}
ALLOWED_SCALAR_TYPES: Final[frozenset[str]] = frozenset({"s", "b", "u", "t"})
# The only descriptor on this surface. The sound itself stays on that socket.
DESCRIPTOR_ARGUMENT: Final[tuple[str, str, str]] = ("OpenAudio", "out", "h")
ALLOWED_MAP_TYPE: Final[str] = "a{ss}"
ALLOWED_MAP_ARRAY_TYPE: Final[str] = "aa{ss}"
MAJOR: Final[re.Pattern[str]] = re.compile(
    rf"^{re.escape(INTERFACE_PREFIX)}(0|[1-9][0-9]*)$")
