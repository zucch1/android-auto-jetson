#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tools/ipc/dbus_contract.py check --xml docs/dbus/org.custom.AndroidAutoReceiver1.xml
"""D-Bus control contract schema validation and codegen (task 21).

The checked schema defines the methods, signals, properties and SemVer
metadata for org.custom.AndroidAutoReceiver1. The introspection
XML (docs/dbus/org.custom.AndroidAutoReceiver1.xml) is the contract authority;
this tool validates it against the checked schema and, in ``generate`` mode,
embeds it into a generated C++ header that the runtime serves as its
introspection. Malformed XML, an unknown major version, any drift from the
checked schema, and any high-rate/audio/video payload type fail with a named
``DBUS_CONTRACT_*`` diagnostic on stdout and exit 1 (nothing is generated).
Exit 0 prints a ``dbus-contract PASS`` summary; exit 2 is usage error.
"""
from __future__ import annotations

import argparse
import sys
import xml.etree.ElementTree as ET
import xml.parsers.expat as expat
from dataclasses import dataclass
from pathlib import Path
from typing import Final

sys.path.insert(0, str(Path(__file__).resolve().parent))

from dbus_contract_schema import (
    ALLOWED_MAP_ARRAY_TYPE,
    ALLOWED_MAP_TYPE,
    ALLOWED_SCALAR_TYPES,
    DESCRIPTOR_ARGUMENT,
    INTERFACE,
    INTERFACE_PREFIX,
    MAJOR,
    METHODS,
    OBJECT_PATH,
    PROPERTIES,
    SEMVER,
    SEMVER_ANNOTATION,
    SIGNALS,
)

# One argument must declare exactly one complete D-Bus type from this set.
ALLOWED_METHOD_TYPES: Final[frozenset[str]] = (
    ALLOWED_SCALAR_TYPES | {ALLOWED_MAP_TYPE, ALLOWED_MAP_ARRAY_TYPE}
)
ALLOWED_SINGLE_TYPES: Final[frozenset[str]] = ALLOWED_METHOD_TYPES

# XML whitespace is the four XML whitespace characters only; str.isspace()
# would also accept Unicode whitespace the contract does not permit.
XML_WHITESPACE: Final[frozenset[str]] = frozenset(" \t\r\n")

# Structural allowlist for the contract XML (per-element required attributes,
# optional attributes and allowed element children). Comments are allowed
# everywhere with arbitrary content; processing instructions are rejected by
# check_lexical and skipped here. The grammar is contract-specific: only the
# shapes the checked schema needs, not the full D-Bus introspection grammar.
STRUCTURE: Final[dict[str, tuple[tuple[str, ...], tuple[str, ...], frozenset[str]]]] = {
    "node": (("name",), (), frozenset({"interface"})),
    "interface": (("name",), (), frozenset({"annotation", "method", "signal", "property"})),
    "method": (("name",), (), frozenset({"arg"})),
    "signal": (("name",), (), frozenset({"arg"})),
    "arg": (("type",), ("name", "direction"), frozenset()),
    "property": (("name", "type", "access"), (), frozenset()),
    "annotation": (("name", "value"), (), frozenset()),
}


@dataclass(frozen=True, slots=True)
class Violation:
    code: str
    detail: str

    def render(self) -> str:
        return f"{self.code} {self.detail}"


def interface_major(name: str) -> int | None:
    match = MAJOR.match(name)
    return int(match.group(1)) if match else None


def is_high_rate(type_str: str) -> bool:
    """Bulk, binary or fd payload shapes: byte arrays and any array other than
    the bounded string map / string-map array, unix fds, variants, structs and
    dict entries."""
    return (type_str.startswith("a") and type_str not in {ALLOWED_MAP_TYPE, ALLOWED_MAP_ARRAY_TYPE}) \
        or type_str.startswith(("(", "{")) or type_str in {"h", "v"}


def check_members(interface: ET.Element) -> list[Violation]:
    """Validates every ORIGINAL member and argument before any lookup table is
    built: duplicates are detected on the raw lists (never masked by dict
    collapse), argument directions must be declared or default correctly, and
    every argument's type is inspected independently of its direction."""
    violations: list[Violation] = []

    def record(code: str, detail: str) -> None:
        violations.append(Violation(code, detail))

    def check_type(kind: str, name: str, type_str: str, direction: str | None = None) -> None:
        if not type_str:
            record("DBUS_CONTRACT_BAD_SIGNATURE", f"{kind} {name} argument without type")
            return
        allowed = ALLOWED_SCALAR_TYPES if kind == "signal" else ALLOWED_SINGLE_TYPES
        if type_str in allowed or (name, direction, type_str) == DESCRIPTOR_ARGUMENT:
            return
        if is_high_rate(type_str) or (
            kind == "signal" and type_str in {ALLOWED_MAP_TYPE, ALLOWED_MAP_ARRAY_TYPE}
        ):
            record("DBUS_CONTRACT_HIGH_RATE_PAYLOAD",
                   f"{kind} {name} carries type '{type_str}'")
            return
        record("DBUS_CONTRACT_BAD_SIGNATURE",
               f"{kind} {name} argument must declare exactly one complete type, got '{type_str}'")

    def member_args(node: ET.Element, kind: str, name: str) -> tuple[str, str]:
        in_types: list[str] = []
        out_types: list[str] = []
        for arg in node.findall("arg"):
            type_str = arg.get("type", "")
            check_type(kind, name, type_str, arg.get("direction"))
            declared = arg.get("direction")
            if kind == "method":
                direction = declared if declared is not None else "in"
                if direction not in ("in", "out"):
                    record("DBUS_CONTRACT_BAD_DIRECTION",
                           f"method {name} argument direction '{declared}'")
                    continue
                (in_types if direction == "in" else out_types).append(type_str)
            else:
                if declared is not None:
                    record("DBUS_CONTRACT_BAD_DIRECTION",
                           f"signal {name} argument direction '{declared}'")
                    continue
                in_types.append(type_str)
        return "".join(in_types), "".join(out_types)

    groups = {
        "method": interface.findall("method"),
        "signal": interface.findall("signal"),
        "property": interface.findall("property"),
    }

    seen: set[tuple[str, str]] = set()
    for kind, nodes in groups.items():
        for node in nodes:
            name = node.get("name", "")
            if (kind, name) in seen:
                record("DBUS_CONTRACT_DUPLICATE_MEMBER", f"{kind} {name}")
            seen.add((kind, name))

    signatures: dict[str, dict[str, tuple[str, str]]] = {"method": {}, "signal": {}}
    for kind in ("method", "signal"):
        for node in groups[kind]:
            name = node.get("name", "")
            signatures[kind].setdefault(name, member_args(node, kind, name))

    for name, expected in METHODS.items():
        got = signatures["method"].get(name)
        if got is None:
            record("DBUS_CONTRACT_MISSING_METHOD", name)
            continue
        if got != expected:
            record("DBUS_CONTRACT_BAD_SIGNATURE",
                   f"{name} expected {expected} got {got}")
    for name in signatures["method"]:
        if name not in METHODS:
            record("DBUS_CONTRACT_UNEXPECTED_METHOD", name)

    for name, expected in SIGNALS.items():
        got = signatures["signal"].get(name)
        if got is None:
            record("DBUS_CONTRACT_MISSING_SIGNAL", name)
            continue
        if got[0] != expected:
            record("DBUS_CONTRACT_SIGNAL_MISMATCH",
                   f"{name} expected '{expected}' got '{got[0]}'")
    for name in signatures["signal"]:
        if name not in SIGNALS:
            record("DBUS_CONTRACT_UNEXPECTED_SIGNAL", name)

    for node in groups["property"]:
        name = node.get("name", "")
        got = node.get("type", "")
        check_type("property", name, got)
        expected = PROPERTIES.get(name)
        if expected is None:
            record("DBUS_CONTRACT_UNEXPECTED_PROPERTY", name)
            continue
        if got != expected or node.get("access") != "read":
            record("DBUS_CONTRACT_PROPERTY_MISMATCH",
                   f"{name} expected read-only '{expected}' got '{got}/{node.get('access')}'")
    for name in PROPERTIES:
        if not any(node.get("name") == name for node in groups["property"]):
            record("DBUS_CONTRACT_MISSING_PROPERTY", name)

    for child in interface:
        if child.tag is ET.Comment or child.tag is ET.PI:
            continue
        if child.tag not in {"method", "signal", "property", "annotation"}:
            record("DBUS_CONTRACT_UNEXPECTED_INTERFACE_CHILD", f"interface child <{child.tag}>")
    return violations



def segment_of(node: ET.Element) -> str:
    name = node.get("name")
    return f"{node.tag} {name}" if name is not None else str(node.tag)


def check_lexical(text: str) -> list[Violation]:
    """Parser-level rejects that ElementTree silently drops: a DTD, processing
    instructions (the XML declaration excepted, which expat never reports as
    one) and namespace declarations must fail closed even though
    ``ET.fromstring`` never surfaces them. The same input is replayed through
    expat with explicit handlers so none of these can disappear silently.

    The replay runs WITHOUT namespace processing: raw element/attribute names
    keep their prefixes and xmlns declarations arrive as ordinary attributes,
    so a namespace URI can never abort the replay (a separator-based replay
    raises on a URI containing the separator and, swallowed, hid both the
    declaration and any following construct). Every replay failure is itself a
    named rejection: ElementTree already accepted the input, so incomplete
    lexical evidence must fail closed."""
    violations: list[Violation] = []
    parser = expat.ParserCreate()

    def doctype(name: str, system_id: str, public_id: str, has_internal: int) -> None:
        del system_id, public_id, has_internal
        violations.append(Violation("DBUS_CONTRACT_UNEXPECTED_DOCTYPE", f"doctype {name}"))

    def processing_instruction(target: str, data: str) -> None:
        del data
        violations.append(Violation("DBUS_CONTRACT_UNEXPECTED_PROCESSING_INSTRUCTION",
                                    f"pi {target}"))

    def start_element(name: str, attrs: dict[str, str]) -> None:
        if name == "xmlns" or name.startswith("xmlns:"):
            prefix = name.removeprefix("xmlns").removeprefix(":") or "xmlns"
            violations.append(Violation("DBUS_CONTRACT_UNEXPECTED_NAMESPACE",
                                        f"namespace '{prefix}'"))
        elif ":" in name:
            violations.append(Violation("DBUS_CONTRACT_UNEXPECTED_NAMESPACE",
                                        f"element name '{name}'"))
        for key in attrs:
            if key == "xmlns" or key.startswith("xmlns:"):
                prefix = key.removeprefix("xmlns").removeprefix(":") or "xmlns"
                violations.append(Violation("DBUS_CONTRACT_UNEXPECTED_NAMESPACE",
                                            f"namespace '{prefix}'"))
            elif ":" in key:
                violations.append(Violation("DBUS_CONTRACT_UNEXPECTED_NAMESPACE",
                                            f"attribute name '{key}'"))

    parser.StartDoctypeDeclHandler = doctype
    parser.ProcessingInstructionHandler = processing_instruction
    parser.StartElementHandler = start_element
    try:
        parser.Parse(text, True)
    except expat.ExpatError as exc:
        violations.append(Violation("DBUS_CONTRACT_MALFORMED_XML", f"lexical replay {exc}"))
    return violations


def check_structure(root: ET.Element) -> list[Violation]:
    """Structural allowlist over the parsed tree: the exact element/attribute
    grammar of STRUCTURE, no nesting, whitespace-only element text and tails,
    and annotations only where the checked schema admits them."""
    violations: list[Violation] = []

    def record(code: str, detail: str) -> None:
        violations.append(Violation(code, detail))

    def segment(node: ET.Element) -> str:
        name = node.get("name")
        return f"{node.tag} {name}" if name is not None else str(node.tag)

    def check_text(text: str | None, context: str, kind: str) -> None:
        if text and any(character not in XML_WHITESPACE for character in text):
            record("DBUS_CONTRACT_UNEXPECTED_TEXT", f"{context} {kind}")

    def check_names(node: ET.Element, context: str) -> None:
        if not isinstance(node.tag, str) or node.tag.startswith("{") or "}" in node.tag:
            record("DBUS_CONTRACT_UNEXPECTED_NAMESPACE", f"{context} name '{node.tag}'")
        for key in node.attrib:
            if key.startswith("{") or "}" in key:
                record("DBUS_CONTRACT_UNEXPECTED_NAMESPACE", f"{context} name '{key}'")

    def walk(node: ET.Element, trail: tuple[str, ...]) -> None:
        context = "/".join(trail + (segment(node),))
        check_names(node, context)
        check_text(node.text, context, "text")
        required, optional, allowed = STRUCTURE.get(node.tag, ((), (), frozenset()))
        for key in required:
            if key not in node.attrib:
                record("DBUS_CONTRACT_MISSING_ATTRIBUTE", f"{context} missing attribute '{key}'")
        for key in node.attrib:
            if key not in required and key not in optional:
                record("DBUS_CONTRACT_UNEXPECTED_ATTRIBUTE", f"{context} attribute '{key}'")
        for child in node:
            if child.tag is ET.Comment:
                check_text(child.tail, context, "tail")
                continue
            if child.tag is ET.PI:
                target = (child.text or "").split(" ", 1)[0]
                record("DBUS_CONTRACT_UNEXPECTED_PROCESSING_INSTRUCTION", f"pi {target}")
                check_text(child.tail, context, "tail")
                continue
            child_context = f"{context}/{segment(child)}"
            if child.tag == "annotation":
                if node.tag != "interface" or child.get("name") != SEMVER_ANNOTATION:
                    record("DBUS_CONTRACT_UNEXPECTED_ANNOTATION",
                           f"{context} annotation '{child.get('name', '')}'")
            elif child.tag not in allowed:
                if node.tag == "node":
                    record("DBUS_CONTRACT_UNEXPECTED_ROOT_CHILD",
                           f"{context} child <{child.tag}>")
                elif node.tag == "interface":
                    record("DBUS_CONTRACT_UNEXPECTED_INTERFACE_CHILD",
                           f"{context} child <{child.tag}>")
                elif node.tag in {"method", "signal", "property"}:
                    record("DBUS_CONTRACT_UNEXPECTED_MEMBER_CHILD",
                           f"{context} child <{child.tag}>")
                else:
                    record("DBUS_CONTRACT_UNEXPECTED_ELEMENT", f"{context} child <{child.tag}>")
            check_text(child.tail, child_context, "tail")
            walk(child, trail + (segment(node),))

    walk(root, ())
    return violations


def check_semver(interface: ET.Element) -> list[Violation]:
    """SemVer metadata, checked on the ORIGINAL annotation list: duplicate
    names are detected before any value is selected, so a last-write-wins
    dictionary can never establish validity."""
    violations: list[Violation] = []
    seen: dict[str, str] = {}
    for annotation in interface.findall("annotation"):
        name = annotation.get("name", "")
        if name in seen:
            violations.append(Violation("DBUS_CONTRACT_DUPLICATE_ANNOTATION",
                                        f"{segment_of(annotation)} duplicate annotation '{name}'"))
            continue
        seen[name] = annotation.get("value", "")
    value = seen.get(SEMVER_ANNOTATION)
    if value is None:
        violations.append(Violation("DBUS_CONTRACT_MISSING_SEMVER", SEMVER_ANNOTATION))
        return violations
    if value != SEMVER:
        violations.append(Violation("DBUS_CONTRACT_SEMVER_MISMATCH",
                                    f"{SEMVER_ANNOTATION} expected '{SEMVER}' got '{value}'"))
        return violations
    parts = value.split(".")
    if len(parts) != 3 or not all(p.isdigit() for p in parts):
        violations.append(Violation("DBUS_CONTRACT_SEMVER_MISMATCH",
                                    f"'{value}' is not MAJOR.MINOR.PATCH"))
        return violations
    if int(parts[0]) != interface_major(interface.get("name", "")):
        violations.append(Violation("DBUS_CONTRACT_SEMVER_MISMATCH",
                                    f"semver major {parts[0]} != interface-name major"))
    return violations


def check_document(text: str) -> tuple[list[Violation], ET.Element | None]:
    try:
        root = ET.fromstring(
            text, parser=ET.XMLParser(target=ET.TreeBuilder(insert_comments=True,
                                                            insert_pis=True)))
    except ET.ParseError as exc:
        return [Violation("DBUS_CONTRACT_MALFORMED_XML", str(exc))], None
    violations: list[Violation] = check_lexical(text)
    if root.tag != "node":
        violations.append(Violation("DBUS_CONTRACT_UNEXPECTED_ELEMENT", f"root <{root.tag}>"))
        return violations, None
    if root.get("name") != OBJECT_PATH:
        violations.append(Violation("DBUS_CONTRACT_WRONG_OBJECT_PATH",
                                    f"expected {OBJECT_PATH} got {root.get('name')}"))
    interfaces = root.findall("interface")
    if len(interfaces) != 1:
        violations.append(Violation("DBUS_CONTRACT_UNEXPECTED_ELEMENT",
                                    f"expected 1 interface got {len(interfaces)}"))
        return violations, None
    interface = interfaces[0]
    name = interface.get("name", "")
    if name != INTERFACE:
        major = interface_major(name)
        if major is not None and major != 1:
            violations.append(Violation("DBUS_CONTRACT_UNSUPPORTED_MAJOR",
                                        f"{name} (supported: {INTERFACE})"))
        else:
            violations.append(Violation("DBUS_CONTRACT_WRONG_INTERFACE", name))
        return violations, None
    violations.extend(check_structure(root))
    violations.extend(check_semver(interface))
    violations.extend(check_members(interface))
    return violations, root


def xml_octal_chunks(text: str, chunk_bytes: int = 24) -> list[str]:
    """Encodes the XML text as fixed-width three-digit octal escapes so no
    input byte sequence (quotes, backslashes, newlines, delimiter look-alikes,
    arbitrary UTF-8) can collide with the C++ string-literal syntax."""
    escapes = [f"\\{byte:03o}" for byte in text.encode("utf-8")]
    return ["".join(escapes[index:index + chunk_bytes])
            for index in range(0, len(escapes), chunk_bytes)]


def generate(text: str, root: ET.Element) -> str:
    interface = root.find("interface")
    assert interface is not None

    def quoted(items: list[str]) -> str:
        return ", ".join(f'"{n}"' for n in items)

    method_names = list(METHODS)
    method_in = [METHODS[name][0] for name in method_names]
    method_out = [METHODS[name][1] for name in method_names]
    signal_names = list(SIGNALS)
    property_names = list(PROPERTIES)
    indexed = ("SetProjectionMode", "SetTransportEnabled", "ListVideoOptions",
               "GetVideoSettings", "SetVideoPath", "SetVideoProfile", "ReportVideoPath",
               "SetContentMargins", "GetContentMarginsStatus",
               "GetDisplayDescription", "SetDisplayDescription",
               "GetExtendedCapabilities", "SetDayNight", "GetDayNight",
               "ApplySettingsNow", "GetApplyStatus",
               "GetRuntimeSettings", "SetRuntimeSetting", "ResetRuntimeSetting", "SetScreenVisible", "SetLocationProvider", "PushLocation", "SetNavigationFocus", "GetNavigationFocus",
               "GetResources", "GrantResource", "RefuseResource", "RevokeResource", "GetGrant", "ReleaseAll", "ResumeGrants", "StartSession", "ListAttachedPhones", "ConfirmScreenRetired", "AdoptBondedPhone", "LookupPhone", "ReportVideoSupport",
               "OpenAudio", "ConfirmAudioRetired", "ReplyAudioFocus", "SetAudioFocus")
    method_indexes = "\n".join(
        f"inline constexpr std::size_t k{name}Index = {method_names.index(name)};"
        for name in indexed
    )
    literal = "\n".join(f'    "{chunk}"' for chunk in xml_octal_chunks(text))
    byte_length = len(text.encode("utf-8"))

    return f"""// SPDX-License-Identifier: GPL-3.0-or-later
// GENERATED by tools/ipc/dbus_contract.py from the checked D-Bus contract
// XML. Do not edit; regenerate via the aa_dbus_contract_codegen target.
#pragma once

#include <array>
#include <cstddef>
#include <string_view>

namespace aa::ipc::dbus_contract {{

inline constexpr char kIntrospectionXmlLiteral[] =
{literal};
inline constexpr std::size_t kIntrospectionXmlBytes = {byte_length};
static_assert(sizeof(kIntrospectionXmlLiteral) - 1 == kIntrospectionXmlBytes);
inline constexpr std::string_view kIntrospectionXml{{kIntrospectionXmlLiteral,
                                                    kIntrospectionXmlBytes}};
inline constexpr std::string_view kInterfaceName = "{INTERFACE}";
inline constexpr std::string_view kObjectPath = "{OBJECT_PATH}";
inline constexpr std::string_view kContractSemVer = "{SEMVER}";
inline constexpr std::array<std::string_view, {len(method_names)}> kMethodNames{{{{ {quoted(method_names)} }}}};
inline constexpr std::array<std::string_view, {len(method_in)}> kMethodInSignatures{{{{ {quoted(method_in)} }}}};
inline constexpr std::array<std::string_view, {len(method_out)}> kMethodOutSignatures{{{{ {quoted(method_out)} }}}};
{method_indexes}
inline constexpr std::array<std::string_view, {len(signal_names)}> kSignalNames{{{{ {quoted(signal_names)} }}}};
inline constexpr std::array<std::string_view, {len(property_names)}> kPropertyNames{{{{ {quoted(property_names)} }}}};

}}  // namespace aa::ipc::dbus_contract
"""


def main() -> int:
    parser = argparse.ArgumentParser(description="validate/generate the D-Bus control contract")
    parser.add_argument("mode", choices=("check", "generate"))
    parser.add_argument("--xml", required=True, type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()

    if args.mode == "generate" and args.out is None:
        print("usage: generate requires --out", file=sys.stderr)
        return 2
    try:
        # Byte-preserving read: read_text() normalizes newlines, which would
        # contradict the byte-for-byte introspection/embedding comparison.
        text = args.xml.read_bytes().decode("utf-8")
    except (OSError, UnicodeDecodeError) as exc:
        print(f"DBUS_CONTRACT_UNREADABLE {exc}", file=sys.stderr)
        return 2

    violations, root = check_document(text)
    if violations:
        for violation in violations:
            print(f"dbus-contract FAIL {violation.render()}")
        return 1

    assert root is not None
    if args.mode == "generate":
        assert args.out is not None
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(generate(text, root), encoding="utf-8")
    print(f"dbus-contract PASS interface={INTERFACE} methods={len(METHODS)} "
          f"signals={len(SIGNALS)} properties={len(PROPERTIES)} semver={SEMVER}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
