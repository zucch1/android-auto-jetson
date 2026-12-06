# SPDX-License-Identifier: GPL-3.0-or-later
# Helper and retirement suites are registered once in cmake/SystemHelper.cmake
# with LABELS "system_helper;wireless_e2e" so `ctest -L wireless_e2e` covers
# the full wireless matrix without running those 14 suites twice.
add_test(NAME wireless_e2e_core COMMAND aa_wired_e2e_test
    --gtest_filter=WiredE2eHappy.*:WiredE2eAuth.*:WiredE2eInputWire.*)
set_tests_properties(wireless_e2e_core PROPERTIES TIMEOUT 120 LABELS "wireless_e2e")
add_test(NAME wireless_e2e_core_channels COMMAND aa_channel_services_test --gtest_filter=WifiProjectionRouting.*:ChannelWireReject.*)
set_tests_properties(wireless_e2e_core_channels PROPERTIES TIMEOUT 60 LABELS "wireless_e2e")
add_test(NAME wireless_e2e_core_wifi COMMAND aa_protocol_adapter_test --gtest_filter=WifiProjection.*)
set_tests_properties(wireless_e2e_core_wifi PROPERTIES TIMEOUT 60 LABELS "wireless_e2e")
