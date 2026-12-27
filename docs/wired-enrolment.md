# Wired enrolment (#133)

Approving a new wired phone through the receiver's authenticated D-Bus control
contract (`org.custom.AndroidAutoReceiver1`). Before #133, wired approvals were
written into `approved-phones.json` outside the product.

The flow follows the wireless `RequestAddPhone` / `ConfirmPhonePairing` shape,
so one consumer UI (the infotainment Qt/QML UI is the intended registered
consumer) drives wired and wireless enrolment the same way. Nothing is ever
auto-approved. A successful AOA switch is never trust. A phone becomes a
candidate only when admission has refused it.

## Contract sequence (consumer side)

1. `RegisterConsumer(s)`: the caller owns the consumer name and runs as the
   session user. Every step below is refused for any other caller.
2. `RequestAddPhone() -> t`: returns a one-time request id and emits
   `PairingRequest`. The id is bound to a snapshot of the identity of the
   attempt admission last refused. It fails with `trust_unknown_phone` if
   nothing was refused, or if the refusal is older than 120 s. It fails with
   `trust_port_only_requires_opt_in` for a serial-less phone, which this flow
   never grants.
3. `GetPairingCandidate(t) -> a{ss}`: returns `transport` (`wired`), `label`
   and `strength` (`serial-backed`). The label is the receiver's per-process
   pseudonym, and the receiver's refusal log line shows the same value as
   `phone_id`. It never carries a raw serial, AOA string or port. Only the
   consumer holding the request can call it, and nothing is broadcast. A
   wireless request has no wired candidate: the call fails with
   `Error.NotWiredCandidate` (`trust_not_wired_candidate`) and leaves that
   request pending and untouched. The method and its errors arrived in
   contract 1.1.0 (see `docs/dbus/README.md`).
4. Show the label and ask a human yes or no. A yes is `ConfirmPhonePairing(t)`.
   A no is `CancelPhonePairing(t)`, which writes nothing.
5. A confirm before step 3 is refused (`trust_rejected`) and the request
   closes: an unseen phone is never approved. A confirm after the 60 s window
   meets a request that has already closed (`PairingClosed`). The id is one-use
   either way.
6. A confirmed yes writes the bound identity to the store durably
   (`ApprovedPhoneStore::approve`, atomic replace) and emits `PairingOpened`.
   Close the window afterwards with `CancelPhonePairing(t)`; the approval stays.
7. Durable means the directory sync after the rename succeeded. If the rename
   lands but that sync fails, the receiver keeps the written record and
   retries the sync up to 3 times. If it still fails, `ConfirmPhonePairing`
   fails with `Error.NotDurable` (`trust_store_not_durable`), the request
   closes, and the consumer must not report an approval. The record may still
   be on disk; whether it survives a crash is unknown.
8. When the disk is slow (#90), the write goes on after `ConfirmPhonePairing`
   has answered `Error.ApprovalPending`. The receiver keeps serving the bus,
   past the window and past a stop request, until the write has ended, then
   reports the outcome as in steps 6 and 7 and stays one more second. After
   45 s it gives up, logs `approval_result_unknown` and exits. See "Approving a phone on a slow
   disk" in the [integration contract](INTEGRATION-CONTRACT.md#approving-a-phone-on-a-slow-disk).

Consumer loss (name owner change, `UnregisterConsumer`) closes every
outstanding request without writing anything.

## Receiver side

`aa-wired-receiver --wired-enrolment` (requires the bus, so not `--no-bus`):

- If admission refuses the phone (`transport_unauthorized_peer`), the receiver
  logs the usual refusal line and then
  `{"event":"wired_enrolment_open","phone_id":"<label>","window_ms":120000}`.
  It then serves the contract on the store-owner thread (`app::WiredEnrolment`
  is the `PhoneDirectory`).
- It ends on the enrolment's own completion result, not on whether the
  store now admits the phone. A durable approval logs
  `wired_enrolment_approved` and exits 0. An approval that is written but not
  durable (step 7) logs `wired_enrolment_not_durable` and exits 1. After a
  durable approval, start the receiver again for a fresh admission check.
  The receiver resets a phone still in accessory mode and checks its
  phone-mode identity. If the phone stays in accessory mode, it resets it again
  for up to 12 seconds and gives up 5 seconds after the last reset. A serial-backed
  approval works on any selected port. After a live link loss, the receiver allows
  30 seconds by default to return to active projection. Use `--reconnect-ms` to
  configure that window (1–120000 ms).
- With no approval inside the window (or `--duration-ms`), it logs
  `wired_enrolment_closed` and exits 3, as without the flag.
- While the request is open it takes the refused phone out of accessory mode and
  logs `enrol_phone_released`. Otherwise the phone keeps a USB car session open and
  drops the next Wi-Fi session with it (#539). This takes up to 17 s, and the
  receiver serves the bus and does not exit until it has ended. A stop signal
  skips it.
- If admission succeeds, enrolment closes before the session starts. Pairing
  requests are then refused again, and `ForgetPhone` goes through the session
  path.

Without `--wired-enrolment` the receiver behaves as before: a refusal exits 3
and the bus refuses `RequestAddPhone`.

## Reference consumer: `aa-wired-enrol`

`aa-wired-enrol [--consumer-name NAME] [--answer-budget-ms N]` is for tests
and owner bring-up. It registers, requests, shows the candidate and asks
`Approve this phone? [y/N]` on the terminal. Only `y` or `yes` (any case,
surrounding spaces ignored) followed by a newline approves. An empty line, any other text, EOF, a partial line with no
newline, more than 64 bytes, or no complete line within the budget (default
50 s, `--answer-budget-ms` 1..50000) declines and cancels the request. The
answer is read incrementally against one deadline, so a writer that sends a
partial line and keeps the input open cannot hold the tool past it. Exit
codes: 0 approved, 1 declined, 2 usage, 3 failed (including a not-durable
approval), 4 the approval was still being saved when the receiver left or 60 s
passed, so check `ListPhones`. It must run as the receiver's user on the same session bus.

Owner bring-up:

```sh
aa-wired-receiver --port <port> --wired-enrolment ...   # plug the phone in
aa-wired-enrol                                          # second terminal: check the label, answer y
# start the receiver again (without --wired-enrolment if preferred)
```

## Managed mode (#455)

The packaged supervisor in managed mode does not use `--wired-enrolment` or
`aa-wired-enrol`. Its supervised wired worker runs with `--no-bus`, so it
cannot serve the contract. Instead, the supervisor gives each attached USB
device that matches no approved phone one probe (`aa-wired-receiver
--managed-enrol-probe`, internal). The probe switches the device to accessory
mode, lets the store decide, returns the phone to phone mode and exits, with no
session, audio or video. When
admission refuses the phone, the probe hands the captured identity to the
supervisor over the private fd 3 channel; it is never logged. The supervisor's
directory is this same `app::WiredEnrolment`, sharing the supervisor's
`PairingPolicy`. The receiver opens the request itself and emits
`PairingRequest`; steps 3 to 7 above then apply unchanged. `RequestAddPhone` is
refused in managed mode. A no, an expiry or a not-durable result suppresses
further prompts until the phone is unplugged. Unlike standalone, where the
receiver exits on a not-durable approval, the managed directory keeps running,
so it leaves every wired record whose save is unconfirmed out of `ListPhones`
(and so out of `ListAttachedPhones` and `StartSession`). It retries the
directory sync about once a second until one succeeds. The supervisor syncs
the directory once at startup, before it serves the bus; records loaded at
startup stay out until a sync succeeds. No probe runs between
`ReleaseAll` and `ResumeGrants`. See
[managed wired approval](INTEGRATION-CONTRACT.md#managed-wired-approval).

Wireless trust is unchanged. Wireless enrolment keeps its numeric-comparison
flow (`docs/task36-bluez.md`).
