# Bluetooth and enrolment receipt

BlueZ is `5.72-0ubuntu5.8`, from the run's provenance record.

**Enrolment has not been shown on the evaluated build.** The two pairings below come from older builds and are background only, so `numeric_comparison_accepted`, `helper_bond_acknowledged` and `approval_persisted` are null in `wireless.json`.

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

## Bond reused in the evaluated runs

Build `8db69a23591b09cb3d9e2f058fe075422e7d12f8`, 2026-12-24 EST.

- **Performance runs, 12:18 to 15:02.** The helper let the phone connect to the Android Auto Bluetooth service at 12:29:55.831 and 13:00:53.878, and both stages then projected. The helper allows that service only for a phone whose bond it manages. The saved journal has no confirmation request and no new link key.
- **Live checks, 10:56 to 11:07.** The Bluetooth trace counted one reply with the stored link key. It counted no confirmation request, no completed pairing and no new link key, through a receiver restart and five Wi-Fi drops.
- In both, the approved-phone file and the helper's saved state were the same before and after.

Comparison digits and device addresses are left out.
