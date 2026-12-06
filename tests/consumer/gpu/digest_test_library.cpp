// SPDX-License-Identifier: GPL-3.0-or-later
// Two builds of this file (AA_DIGEST_TEST_BUILD 1 and 2) stand in for two
// decoder library builds in the fingerprint tests (allowlist_test.cpp).
extern "C" int aa_digest_test_library_build() { return AA_DIGEST_TEST_BUILD; }
