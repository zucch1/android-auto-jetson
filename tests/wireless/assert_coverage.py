# SPDX-License-Identifier: GPL-3.0-or-later
# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
# Run: python3 -B tests/wireless/assert_coverage.py build/host-dev
import json
import subprocess
import sys

inventory = subprocess.run(['ctest', '--test-dir', sys.argv[1], '--show-only=json-v1'],
                           capture_output=True, text=True, timeout=30, check=True)
tests = json.loads(inventory.stdout)['tests']
registered = {test['name'] for test in tests}
labels_by_name = {
    test['name']: set(next((p['value'] for p in test.get('properties', []) if p['name'] == 'LABELS'), []))
    for test in tests
}
EXPECTED = {'wireless_' + case for case in ('policy', 'discovery', 'active', 'cli', 'window', 'bluez')} | {
    'wireless_regulatory_sections_fail_closed',
    'wireless_regulatory_countries_and_rules_fail_closed',
    'wireless_regulatory_restrictions_and_unknown_channels_fail_closed',
    'wireless_regulatory_canonical_confirmed_us_reaches_active',
    'wireless_regulatory_equivalent_channel_frequencies',
    'wireless_regulatory_malformed_channel_frequencies_fail_closed',
    'wireless_regulatory_cac_milliseconds_and_legacy_forms',
    'wireless_regulatory_malformed_cac_units_fail_closed',
    'wireless_regulatory_equivalent_formats_preserve_denials',
    'wireless_regulatory_valid_self_managed_country00_overrides_global',
    'wireless_regulatory_every_section_validated_with_cac_units',
    'wireless_regulatory_retained_r2_inputs_remain_blocked',
    'wireless_psk_permissions_and_owner_prevent_contact',
    'wireless_psk_invalid_files_and_content_prevent_contact',
    'wireless_psk_opened_inode_survives_path_substitution',
    'wireless_psk_host_transfer_argv_and_report_are_secret_free',
    'wireless_psk_nm_secret_stdin_and_failure_diagnostics',
    'wireless_psk_nm_happy_argv_and_report_are_secret_free',
    'wireless_watchdog',
}
EXPECTED_WIRELESS_E2E_LABELED = {
    'system_helper_nm_ap_private_bus',
    'system_helper_lifecycle_CompletedLifecycle',
    'system_helper_lifecycle_CompletedLoss',
    'system_helper_lifecycle_CompletedApLoss',
    'system_helper_lifecycle_FailedReplacement',
    'system_helper_bootstrap',
    'system_helper_aaw_frame',
    'system_helper_unit',
    'system_helper_secret',
    'system_helper_bluez_runtime',
    'system_helper_composed_runtime',
    'system_helper_retirement_budget_durable',
    'system_helper_retirement_budget_703',
    'system_helper_retirement_budget_mutex',
}
missing = EXPECTED - registered
if missing:
    sys.exit(f'wireless-coverage FAIL: missing {sorted(missing)}')
missing_labels = sorted(
    name for name in EXPECTED_WIRELESS_E2E_LABELED
    if 'wireless_e2e' not in labels_by_name.get(name, set())
    or 'system_helper' not in labels_by_name.get(name, set())
)
if missing_labels:
    sys.exit(f'wireless-coverage FAIL: missing system_helper/wireless_e2e labels on {missing_labels}')
print(
    f'wireless-coverage PASS: {len(EXPECTED)} required tests registered, '
    f'{len(EXPECTED_WIRELESS_E2E_LABELED)} shared helper tests labeled'
)
