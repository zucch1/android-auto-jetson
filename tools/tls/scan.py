# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tools/tls/scan.py ROOT
#     python3 -B tools/tls/scan.py --print-denylist
#     python3 -B tools/tls/scan.py --print-der-denylist
"""Scan the source tree for credential material.

The only PEM exception is a labeled public compatibility reference pinned by
exact repository-relative path and SHA-256. There is no active exception since
the historical reference was removed.

Rejects:
- any private-key or certificate PEM block, in any armor spelling (CERTIFICATE,
  TRUSTED CERTIFICATE, X509 CERTIFICATE, any *PRIVATE KEY*),
- selected GitHub access token formats, including inside standard base64
  fragments with optional padding and line wrapping (LF or CRLF, optionally
  followed by spaces or tabs),
- any file named headunit.key or headunit.crt (the historical credential names),
- any byte-identical copy of the removed 2026-10-10 credential (digest denylist),
- recognizable re-encodings of that same removed certificate/private key:
  raw DER, whitespace-stripped base64 or hex of any of the above (decoded, then
  matched again as digest or PEM armor; decodes nest),
- any symlink outside Git metadata and known top-level development/cache
  directories. In Git checkouts these directories are excluded only when
  ignored and free of tracked paths;
  symlinks are reported as `symlink-present`,
- non-regular filesystem entries (for example FIFOs), reported as
  `non-regular-source`.

The digest denylist pins the two distinct historical byte strings that were
published in three copies each (original SHA-256 identities, recorded as the
originals of the sanitization record in third_party/provenance/inventory.json),
plus their DER shapes (X.509 certificate DER; RSA private key as PKCS#1 and
PKCS#8 DER). The DER digests are derived fingerprints of the same recorded
historical identities: DER = the base64 body of the recorded PEM blobs
(git blobs 45ad6cc4fd9fe202fa4e83c98bcc214f11b7332e /
c2b2666a80217d4c1d64d8a9fe85ac39a62016ce, whose SHA-256 identities are the
original_sha256 values in the sanitization record). tests/tls/scan.py
re-derives both families from that record and requires exact agreement.
--print-denylist exposes the PEM-identity digests and --print-der-denylist the
DER-identity digests so tests can bind this gate to the provenance record.

Enforced formats versus one-time manual inspection: everything in the reject
list above is mechanically enforced and regression-tested (the adversarial
cases in tests/tls/scan.py plant each re-encoding under unrelated filenames).
Further transformative containers of the same material (compressed, archived,
encrypted or otherwise wrapped beyond one or more base64/hex layers or PEM
armor) are OUT of enforced scope and were only inspected manually during the
2026-10-10 gate review; absence proofs do not claim them.

Inputs fail closed: the scan root must exist and is a directory, and any
traversal or read error fails the scan. Absence is never reported for a
missing, non-directory or incompletely traversed root.
"""
from pathlib import Path
import base64
import binascii
import hashlib
import re
import stat
import subprocess
import sys
from typing import Final

FORBIDDEN_DIGESTS: Final = frozenset((
    '9e837a172a1eef5b05cda9df9d086753639648a17f76c2c939bcbd094aa972f2',
    '85b5043a09b1ba9464f745e6917bdbaa2bc582fe48cb727a7787c1a832a773e4',
))
FORBIDDEN_DER_DIGESTS: Final = frozenset((
    # X.509 certificate DER (base64 body of the recorded 85b5043a... PEM blob)
    '1c0e0ef9e672dd1a63ab4d61afaa8996a57ca7aa966d1922b97d8f9385ea3c35',
    # RSA private key DER, PKCS#1 RSAPrivateKey (body of the 9e837a17... PEM blob)
    '08e86e4de51208bfa0e8164d99c50daf7f5bfcfa3fe2067dc912cf83f2e99a25',
    # RSA private key DER, PKCS#8 PrivateKeyInfo (same key, wrapped)
    'f13e57175f294891156ed1e363a4dbfc624f6a62ee031f44611d7176d95fbf4a',
))
FORBIDDEN_NAMES: Final = frozenset(('headunit.key', 'headunit.crt'))
MARKER: Final = re.compile(
    rb'-----BEGIN (?:[A-Z0-9]+ )*PRIVATE KEY-----'
    rb'|-----BEGIN (?:[A-Z0-9]+ )*CERTIFICATE-----')
GITHUB_TOKEN: Final = re.compile(
    rb'(?:gh[pousr]_[A-Za-z0-9]{36,}|github_pat_[A-Za-z0-9_]{82,})')
BASE64_ALPHABET: Final = b'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/'
BASE64_MASK: Final = bytes(0 if value in BASE64_ALPHABET else 1 for value in range(256))
BASE64_LINE_BREAK: Final = re.compile(rb'\n(?<=[A-Za-z0-9+/]\n)[ \t]*(?=[A-Za-z0-9+/])')
# The shortest token is 40 bytes, which requires at least 54 base64 characters.
MIN_BASE64_RUN: Final = bytes(54)
BASE64_WINDOW_SIZE: Final = 16 * 1024
# The longest minimum match (github_pat_) takes 124 base64 characters for 93
# decoded bytes. The overlap also leaves room to reach a quartet boundary.
BASE64_WINDOW_OVERLAP: Final = 128
PEM_BLOCK: Final = re.compile(
    rb'-----BEGIN (?:[A-Z0-9]+ )*(?:PRIVATE KEY|CERTIFICATE)-----'
    rb'(.*?)'
    rb'-----END (?:[A-Z0-9]+ )*(?:PRIVATE KEY|CERTIFICATE)-----', re.DOTALL)
HEX: Final = re.compile(rb'[0-9a-fA-F]+')
LOCAL_DIRECTORIES: Final = ('.omo', '.claude', 'build', '.local')
MAX_DERIVED: Final = 16
COMPATIBILITY_DIRECTORY: Final = Path('third_party/compat-credentials')
# The removed reference remains denied. An entry here would identify one
# labeled public reference as (exact repository-relative path, SHA-256).
PUBLIC_COMPATIBILITY_REFERENCE: Final[tuple[Path, str] | None] = None


def derived(data: bytes) -> set[bytes]:
    """Normalize one file body into candidate plaintext shapes.

    Yields the raw bytes plus every re-encoding this gate enforces: base64
    bodies of PEM armor blocks (i.e. DER), and whitespace-stripped base64 or
    hex decodes of any shape already derived (decodes nest, bounded). A
    candidate that fails to decode is skipped, never treated as clean proof.
    """
    seen = {data}
    queue = [data]
    while queue and len(seen) < MAX_DERIVED:
        blob = queue.pop()
        for body in PEM_BLOCK.findall(blob):
            try:
                decoded = base64.b64decode(b''.join(body.split()), validate=True)
            except (binascii.Error, ValueError):
                continue
            if decoded and decoded not in seen:
                seen.add(decoded)
                queue.append(decoded)
        stripped = b''.join(blob.split())
        if stripped:
            try:
                decoded = base64.b64decode(stripped, validate=True)
            except (binascii.Error, ValueError):
                decoded = b''
            if decoded and decoded not in seen:
                seen.add(decoded)
                queue.append(decoded)
            if len(stripped) % 2 == 0 and HEX.fullmatch(stripped):
                decoded = bytes.fromhex(stripped.decode('ascii'))
                if decoded and decoded not in seen:
                    seen.add(decoded)
                    queue.append(decoded)
    return seen


def base64_window_has_token(window: bytes) -> bool:
    # The complete base64 sextets for the token's initial 'gh' or 'gi' are
    # Z2, do/dp, or na, depending on its byte position within the quartet.
    if not (b'Z2' in window or b'do' in window or b'dp' in window or b'na' in window):
        return False
    # A token can start at any of three decoded byte positions. A clipped
    # fragment can also start anywhere in a four-character base64 quartet.
    for offset in range(4):
        fragment = window[offset:]
        if len(fragment) % 4 == 1:
            fragment = fragment[:-1]  # A lone sextet cannot yield a byte.
        decoded = base64.b64decode(fragment + b'=' * (-len(fragment) % 4))
        if GITHUB_TOKEN.search(decoded):
            return True
    return False


def embedded_base64_token(blob: bytes) -> bool:
    """Scan every qualifying run with bounded, overlapping decode windows."""
    if len(blob) < len(MIN_BASE64_RUN):
        return False

    blob = BASE64_LINE_BREAK.sub(b'', blob.replace(b'\r\n', b'\n'))
    # Locate long runs with bytes.find rather than trying a regex at every byte.
    mask = blob.translate(BASE64_MASK)
    cursor = 0
    while True:
        start = mask.find(MIN_BASE64_RUN, cursor)
        if start == -1:
            return False
        end = mask.find(b'\x01', start + len(MIN_BASE64_RUN))
        if end == -1:
            end = len(blob)
        while True:
            window_end = min(end, start + BASE64_WINDOW_SIZE)
            if base64_window_has_token(blob[start:window_end]):
                return True
            if window_end == end:
                break
            start = window_end - BASE64_WINDOW_OVERLAP
        cursor = end + 1


def hits(data: bytes, *, permit_public_pem: bool = False) -> bool:
    """Return True when any derived shape is a known identity or a credential marker."""
    digests = FORBIDDEN_DIGESTS | FORBIDDEN_DER_DIGESTS
    for blob in derived(data):
        if hashlib.sha256(blob).hexdigest() in digests:
            return True
        if GITHUB_TOKEN.search(blob) or (not permit_public_pem and MARKER.search(blob)):
            return True
    return embedded_base64_token(data)


def excluded_directories(root: Path, names: list[str]) -> set[str]:
    candidates = [name for name in LOCAL_DIRECTORIES
                  if name in names and not (root / name).is_symlink()]
    metadata = root / '.git'
    if metadata.is_symlink():
        return set()
    if not metadata.exists():
        return set(candidates)

    paths = [name + '/' for name in candidates]
    tracked = subprocess.run(
        ['git', 'ls-files', '--cached', '-z', '--', '.git', *paths],
        cwd=root, capture_output=True, check=True, timeout=30)
    excluded = {'.git'}
    if not paths:
        return excluded

    tracked_dirs = {path.partition(b'/')[0] for path in tracked.stdout.split(b'\0')}
    ignored = subprocess.run(
        ['git', 'check-ignore', '-z', '--stdin'], cwd=root, capture_output=True,
        input=b''.join(path.encode('ascii') + b'\0' for path in paths), timeout=30)
    if ignored.returncode not in (0, 1):
        raise OSError('cannot determine Git ignore status')
    ignored_paths = set(ignored.stdout.split(b'\0'))
    for name in candidates:
        encoded = name.encode('ascii')
        if encoded not in tracked_dirs and encoded + b'/' in ignored_paths:
            excluded.add(name)
    return excluded


def rejection(root: Path) -> str | None:
    """Return a distinct rejection reason; fail closed on invalid/partial scans.

    Raises ValueError when root is missing or is not a directory, and
    propagates OSError from any traversal or read failure, so neither an
    invalid root nor an incomplete traversal can be reported as clean.
    """
    if not root.is_dir():
        raise ValueError(f'scan root is not a directory: {root}')

    reference = PUBLIC_COMPATIBILITY_REFERENCE
    if reference is not None and reference[0].parent != COMPATIBILITY_DIRECTORY:
        return 'invalid-public-reference-path'
    reference_seen = False

    def raise_error(error: OSError) -> None:
        raise error

    for directory, subdirectories, files in root.walk(on_error=raise_error):
        if directory == root:
            excluded = excluded_directories(root, subdirectories)
            subdirectories[:] = [name for name in subdirectories if name not in excluded]
            if '.git' in excluded and '.git' in files:
                files.remove('.git')
        for name in subdirectories:
            if (directory / name).is_symlink():
                return 'symlink-present'
        for name in files:
            path = directory / name
            mode = path.lstat().st_mode
            if stat.S_ISLNK(mode):
                return 'symlink-present'
            if not stat.S_ISREG(mode):
                return 'non-regular-source'
            if name in FORBIDDEN_NAMES:
                return 'credential-material-present'
            data = path.read_bytes()
            is_reference = reference is not None and path.relative_to(root) == reference[0]
            if is_reference:
                if hashlib.sha256(data).hexdigest() != reference[1]:
                    return 'public-reference-digest-mismatch'
                reference_seen = True
            if hits(data, permit_public_pem=is_reference):
                return 'credential-material-present'
    if reference is not None and not reference_seen:
        return 'public-reference-missing'
    return None


def main() -> int:
    arguments = sys.argv[1:]
    if arguments == ['--print-denylist']:
        for digest in sorted(FORBIDDEN_DIGESTS):
            print(digest)
        return 0
    if arguments == ['--print-der-denylist']:
        for digest in sorted(FORBIDDEN_DER_DIGESTS):
            print(digest)
        return 0
    if len(arguments) != 1:
        print('tls-key-scan: FAIL usage', file=sys.stderr)
        return 1
    try:
        rejected = rejection(Path(arguments[0]).resolve())
    except ValueError:
        print('tls-key-scan: FAIL invalid-root')
        return 1
    except (OSError, subprocess.SubprocessError):
        print('tls-key-scan: FAIL unreadable-source')
        return 1
    if rejected is not None:
        print(f'tls-key-scan: FAIL {rejected}')
        return 1
    if PUBLIC_COMPATIBILITY_REFERENCE is None:
        print('tls-key-scan: PASS zero-credential-copies no-allowlist')
    else:
        print('tls-key-scan: PASS pinned-public-reference-only')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
