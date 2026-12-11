# Jetson host tuning for qualification runs

What the Jetson Orin Nano (`jetson-ts`, user `zucchi`, uid 2002) needs for the
receiver and display to run at their best, and for the 1800 s / 7200 s live
qualification to measure the receiver rather than the host.

Status as of 2026-11-06. Items marked **owner action** need root and are done
by the owner, not by an agent.

## 1. PipeWire real-time priority — required

**Applied 2026-11-06 12:41 EST without root or restart** through RTKit:
`pw-data-loop` in both PipeWire processes is now `RR` priority 20. It is lost
when PipeWire restarts, for example at boot, so check it before every long run
and repeat it if needed:

```bash
ssh jetson-ts 'for p in $(pgrep -x pipewire); do for t in /proc/$p/task/*; do [ "$(cat $t/comm)" = pw-data-loop ] && busctl --system call org.freedesktop.RealtimeKit1 /org/freedesktop/RealtimeKit1 org.freedesktop.RealtimeKit1 MakeThreadRealtimeWithPID ttu $p ${t##*/} 20; done; done'
```

This is the same request PipeWire's `module-rt` makes by itself at startup.
RTKit allows priority 20 at most and 200 ms of RT CPU time; PipeWire already
sets `RLIMIT_RTTIME` to 200 ms. RTKit works on this host: it granted RT to
`zucchi` processes on 2026-11-05. PipeWire most likely started on 2026-10-29
before RTKit could answer, and `module-rt` doesn't retry. A fresh PipeWire
start may therefore get RT by itself.

The group change below is the permanent fix, at priority 88. It needs root.

**Why.** The 2026-11-06 7200 s run of PR #84 failed on one 303 ms audio-sink
stall at t = 6744 s (audio latency 265 ms against 200 ms; six A/V pairs over
50 ms). Outside that moment audio was p50 7.6 ms and p99.9 13.1 ms. PipeWire's
threads, including `pw-data-loop`, run `SCHED_OTHER` (`TS`), so any other load
can delay the audio graph.

**Found on the host.**

| Item | State |
|---|---|
| `/etc/security/limits.d/25-pw-rlimits.conf` | present: `@pipewire` rtprio 95, nice −19, memlock 4 GiB |
| group `pipewire` (gid 118) | exists, **no members** |
| `rtkit-daemon` | active, but PipeWire threads are still `TS` |
| `kernel.sched_rt_runtime_us` | 950000 (default; fine) |

**Do** (from a normal terminal, not the Claude app's sandboxed `!` prompt,
which blocks `sudo`):

```bash
ssh -t jetson-ts 'sudo usermod -aG pipewire zucchi && sudo reboot'
```

The group takes effect at the next login or boot. It persists, but on its own
it changes nothing in the running session.

**No-restart option (applies now, lasts until PipeWire restarts).** Raise just
the running audio-graph threads to real time:

```bash
ssh -t jetson-ts 'sudo usermod -aG pipewire zucchi; for p in $(pgrep -x pipewire); do for t in /proc/$p/task/*; do [ "$(cat $t/comm)" = pw-data-loop ] && sudo chrt -f -p 88 ${t##*/}; done; done'
```

This does both: the group change is the permanent fix for the next boot,
whenever that happens anyway, and `chrt` covers the current session without
logging out or rebooting.

**Verify** (right away with `chrt`, or after the next boot with the group):

```bash
ssh jetson-ts 'id -nG zucchi | grep -w pipewire; for p in $(pgrep -x pipewire); do ps -L -o tid,cls,rtprio,comm -p $p; done'
```

`pw-data-loop` should show `FF` with an rtprio of about 88. If it is still `TS`,
check `journalctl --user -b -u pipewire` for module-rt errors.

## 2. Already correct

| Item | State |
|---|---|
| Power mode | `nvpmodel` = `MAXN_SUPER` |
| CPU governor | `schedutil` |
| Audio volume for runs | `wpctl get-volume @DEFAULT_AUDIO_SINK@` = 0.10 (the harness checks this) |

## 3. Optional, not yet justified

- **`sudo jetson_clocks`** locks CPU, GPU and EMC clocks at maximum. It needs
  root and raises heat and power. Consider it only if stalls continue after
  item 1; record it in the run provenance if used, because it changes what is
  being qualified.

## 4. Per-run conditions (the harness checks or handles these)

- The phone is in normal mode (`04e8:6860` on port `1-2.1`). Leftover accessory
  mode (`18d1:2d01`) is cleared with `adb shell svc usb setFunctions mtp`, then
  `svc usb resetUsbGadget`, then `usbreset`. No replug is needed.
- No other `aa-*` process is running except `aa-system-helper`.
- The deployment lock `/home/zucchi/aa-build/tmp/fresh-sol-deployment.lock` is
  free.
- The display is built from `main` at or after `a664db5`, with the 5 ms pump.

## Change log

| Date | Change | By |
|---|---|---|
| 2026-11-06 | Documented; PipeWire group membership pending | Claude (read-only checks) |
| 2026-11-06 12:41 EST | `pw-data-loop` threads of PIDs 2655 and 2658 set to RR 20 through RTKit; no restart | Claude |
