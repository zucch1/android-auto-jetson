# BlueZ and enrolment receipt

BlueZ is `5.72-0ubuntu5.8`, from the run's provenance record.

**Enrolment has not been shown on the evaluated build.** The records below come from older builds and are background only, so `numeric_comparison_accepted`, `helper_bond_acknowledged` and `approval_persisted` are null in `wireless.json`.

## Pairing on 2026-11-18 (receiver log labelled `c5ccfae`)

| Time (EST) | Record |
| --- | --- |
| 06:23:52 | Pairing window opened |
| 06:23:53 | Comparison received and shown on the Jetson's screen |
| 06:23:58 | Comparison accepted |
| 06:23:58.349 | The helper's managed-bond file was written (file time) |

The helper records a bond in that file, so this shows it acknowledged the bond after the comparison was accepted. The helper's own log from that time was not kept, and nobody recorded whether the two screens were compared.

The receiver's approved-phone file was last written on 2026-10-27, before this pairing. So this pairing does not show a new approval being saved.

## Pairing on 2026-10-29 (`cabc086`, #72)

The comparison was accepted by a script with the owner's advance permission. The phone and the Jetson both reported the bond, with an authenticated key (type 5). This also happened after the approved-phone file was last written.

## Bond reused in the evaluated run

- Build `363a2573b7d10c99950c9aba462d11768d6e5356`, 2026-12-23 23:50 to 2026-12-24 02:24 EST.
- The phone that connected is in the helper's managed-bond file.
- It connected to the Android Auto Bluetooth service at 23:52:00.189 and 00:22:48.970, and both stages then projected.
- The Bluetooth log has no confirmation request and no new link key in the whole run.
- The approved-phone file was the same before and after the run.

Comparison digits and device addresses are left out.
