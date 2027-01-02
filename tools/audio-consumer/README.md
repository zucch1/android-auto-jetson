# Silent audio consumer

Build with `cmake --build --preset host-dev --target aa-audio-consumer`.
Run the [independent Python peer](../../tests/audio_channel/consumer.py) with
`python3 -B tests/audio_channel/consumer.py build/host-dev/aa-audio-consumer`.
It uses a private socket pair and Python's little-endian struct layouts.

```text
aa-audio-consumer FD INCARNATION GRANT SESSION MAX_PAYLOAD DEPTH_MS
```

Pass one connected Unix SEQPACKET descriptor across exec, then close that copy in
the parent. Use the three nonzero ids from OpenAudio, a multiple of four from
1024 through 8192, and a simulated mixer depth from 0 through 300 ms.
Read ATTACH first. Send each [v3 record](../../docs/audio-handoff.md#3-records)
in one packet. For §3.4 use 8192, send START with sequence 1 and the matching
delivery metadata, then append 8192 sample bytes to the PCM vector. The example
SCHEDULE illustrates the layout. Actual speaker times come from the local monotonic clock.

Each role queues independently. The tool checks PCM framing and timing, then
retains only the frame ranges. It simulates a single route at unity slope with
zero device delay and 21 ms scheduling lead on start or underrun. A full depth,
a quiet interval of that length, END or write EOF starts the queue. The tool
publishes snapshots and cumulative positions as it drains. It has no sound
device, resampler, route changes or control bus. It is a codec example, unsuitable
for latency qualification or output proofs.

Keep reading reverse packets while sending. To finish, half-close the writer
and continue reading until EOF. The consumer emits one JSON event and exits
with 0 for `drained`, 1 for `fault`, or exits with 2 for invalid arguments.
