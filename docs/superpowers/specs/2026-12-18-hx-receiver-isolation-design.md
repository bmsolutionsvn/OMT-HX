# HX receiver isolation: per-receiver congestion, keyframe requests, preview routing

Date: 2026-12-18. Branch `feat/receiver-isolation` (worktree `F:\Coding\BreadMedia\.worktrees\omthx-receiver-isolation`),
from OMT-HX `main` at `036cf20`. Origin: `ndi-hx-report.md` follow-up brainstorm (gpt-6-astra, gpt-6.3-astra, Claude),
ranked items 1-5.

## Intent

An HX sender serves several receivers from one encoder. Today one receiver's trouble decides what every receiver gets,
and the logic that decides it reads the wrong data. The goal is the user's chosen policy **B: healthy receivers keep
full quality**; a struggling receiver drops frames and recovers on its own, and only trouble shared by most receivers
(the sender's own uplink) lowers the bitrate.

## Current state (verified in source)

1. `OMTSend.GetVideoStatistics()` (`omt/libomtnet/src/OMTSend.cs:132`) returns the statistics of the **first** connected
   video channel and stops. `Sender::Impl::sendPicture` (`src/link.cpp:328-347`) feeds that one `FramesDropped` count to
   the `BitrateGovernor`, the full `KeyframePolicy` **and** the preview `KeyframePolicy` (`link.cpp:465,479`). A slow
   second receiver is invisible; a slow first receiver pulls everyone to the 40% floor.
2. Keyframe requests: the receiver sends `<OMTHX Keyframe="true" />` (`kKeyframeRequest`, `codec.h`) at most every
   200 ms (`Receiver::Impl::ask`, `link.cpp:990`). The sender collapses all requests into one bool
   (`askedForKeyframe`, `link.cpp:253`) and gives it to both streams' policies. Joins are inferred from a rising
   connection count sampled at most every 100 ms (`hasReceivers`, `link.cpp:275`) and served as `urgent`, which still
   waits `kMinGapMs` = 200 ms after the last keyframe (`KeyframePolicy::next`, `pure.cpp:146`). Measured: a joining
   receiver discards 11-19 frames at 60 fps (`docs/MEASUREMENTS.md`, 2026-11-03).
3. Preview routing: libomtnet sends full HX frames to preview channels unless a preview HX frame was sent within the
   last second (`HX_PREVIEW_HOLD`, `OMTSend.cs:59`, `Send()` ~`:517`). If preview coding fails, preview receivers get
   nothing for up to 1 s.
4. `hasReceivers` uses `omt_send_connections`, which counts **all** channels (audio and metadata too), so an
   audio-only connection keeps video encoding alive through `IdleGate`.
5. omtplugin `OBSOutput.cs:543` calls `NativeOmthx.SenderKeyframe` every 2 s; the library treats an app request as
   urgent, bypassing back-off, so every OBS HX output emits a keyframe 30 times a minute.

## Goals

- Drop counts are read **per video connection**, classified full or preview.
- Full-stream keyframe trouble comes from full connections only; preview-stream trouble from preview connections only.
- The governor steps down only when **more than half** of the full connections dropped within the last 2 s.
  With one full receiver it behaves as today.
- Keyframe requests carry which stream and why; a join is served on the next coded frame.
- libomtnet routes full vs preview frames from an explicit sender flag, not a timer.
- Video is coded only while a **video** receiver is connected.
- OBS output stops forcing periodic keyframes.

## Non-goals

- Moving a slow receiver to a lower rendition automatically (policy C). May build on this later.
- Request IDs, request deadlines, per-receiver histograms, truthful aggregate `bytesSent`/RTT telemetry.
- Live bitrate reconfiguration without encoder reopen; intra-refresh; any encoder change.
- Wire-format changes to video frames.

## Anti-goals

- A slow receiver must not be able to cause more keyframes than today's back-off allows (200 ms doubling to 2 s).
- Older receivers and senders keep working (see Compatibility).
- No behaviour change for a source with exactly one full receiver, other than faster join keyframes.

## Approaches considered

Slow-receiver policy (user's choice):
- A. Everyone follows the worst receiver (today's intent, fixed to see all receivers). Simplest; one bad Wi-Fi client
  lowers the whole studio. Rejected.
- **B. Healthy receivers keep full quality** (chosen). Slow receiver drops and recovers via rate-limited keyframes;
  governor reacts to majority trouble only.
- C. Auto-move the slow receiver to the preview rendition. Most work, viewer sees a sudden soft picture. Deferred.

Preview routing signal:
- **New libomt export `omt_send_setpreview(tx, running)`** (chosen): wire unchanged, same pattern as the fork's
  existing `omt_send_fullconnections`.
- A flag bit on each full HX frame: no new export, but the bit travels to receivers on the wire. Rejected.

Keyframe request reason/stream: attributes on the existing request tag (chosen) vs a new message type. Attributes keep
old senders working because they match the `<OMTHX Keyframe` prefix.

## Design

### libomtnet (fork, `omt/libomtnet`)
- Per-channel video snapshot, based on `tests/transport-telemetry/libomtnet-v1.patch`: per connected video channel,
  a process-local connection id, `Preview` classification, cumulative video frames dropped (oversize + pool full,
  i.e. what `statistics.FramesDropped` counts today for video). Reading must not reset any legacy counter.
- `OMTSend.PreviewRunning` (bool, default false). `Send()` routes a non-preview HX frame to full channels only while
  `PreviewRunning` is true, to every channel otherwise. Preview-flagged HX frames go to preview channels only (as now).
  `HX_PREVIEW_HOLD` and `lastHxPreview` are removed.

### libomt (fork, `omt/libomt`)
- `int omt_send_getvideoconnections(omt_send_t*, OMTConnectionStats* out, int max)`: fills up to `max` rows
  `{ int64 id; int preview; int64 framesDropped; }`, returns the number of connected video channels (may exceed
  `max`). Exact struct name/layout is the builder's call; keep it in `libomt.h` with the other exports.
- `void omt_send_setpreview(omt_send_t*, int running)`.

### OMT-HX
- **`ReceiverCongestion`** (new, pure, in `codec.h`/`pure.cpp`, time passed in like `KeyframePolicy`). Input per frame:
  `nowMs` and the connection rows. Output:
  - `fullDropped` / `previewDropped`: monotonic counters that rise by the sum of new drops on full / preview
    connections since the last call (feeds the existing `KeyframePolicy::next(dropped)` contract unchanged).
  - `uplinkDropped`: a monotonic counter that rises only while more than half of the current full connections have
    had a new drop within the last 2 s (`BitrateGovernor::kQuietMs`). Feeds `BitrateGovernor::next(dropped)`.
  - A connection id seen for the first time is a baseline, not new drops; a vanished id is forgotten; a counter that
    goes down is a new baseline.
- `sendPicture`/`sendPreview` use these counters instead of `omt.FramesDropped`.
- **Requests.** `kKeyframeRequest` becomes `<OMTHX Keyframe="true" Stream="full|preview" Reason="join|loss" />`.
  The receiver sends `Reason="join"` until it has admitted its first keyframe in the current stream session (and after
  `restartStream`/`setPreview`), `loss` otherwise; `Stream` reflects the receiver's current preview setting.
  `askedForKeyframe` parses each message and sets per-stream `requested` and per-stream `join`. A message without
  `Stream` (older receiver) counts for both streams as `loss`, which is today's behaviour.
- **`KeyframePolicy` join.** New `join` input: served on the next call unless a join keyframe was already served within
  `kJoinCoalesceMs` = 100 ms (several joins share one). Does not change the trouble gap. The count-based `joined`
  detection in `hasReceivers` stays, for older receivers, and feeds `join` too.
- **Preview flag.** The sender calls `omt_send_setpreview(tx, 1)` after the preview encoder's first sent frame, and
  `omt_send_setpreview(tx, 0)` whenever `previewEncoder` is reset (no preview receivers, refused, idle close, failure);
  turning it off marks the full stream `urgent` so preview receivers now on the full stream get a keyframe.
  Track the last value set to avoid a call per frame.
- **Idle gate.** `hasReceivers` returns true when full + preview video connections > 0, not when
  `omt_send_connections` > 0. Audio is not gated by `IdleGate` and is unaffected.

### omtplugin (separate repo `F:\Coding\BreadMedia\omtplugin`, branch from `master`)
- Remove the 2 s `hxKeyframeCountdown` block (`OBSOutput.cs:543-547`) and its field/initialisation. Receivers ask on
  join; the library's 10 s periodic backstop remains.

## Compatibility

| Pair | Result |
|---|---|
| new sender, old receiver | requests without `Stream` count for both streams as loss (today); join still detected by connection count |
| old sender, new receiver | old sender matches `<OMTHX Keyframe` prefix, ignores attributes |
| old libomt.dll with new omthx | not supported: omthx and libomt ship together (`omthx_copy_runtime`, plugin build scripts) |

## Verification

- Unit (doctest, `tests/pure_test.cpp`): `ReceiverCongestion` baselines, vanished ids, counter reset, one-of-two
  receivers dropping (keyframe trouble yes, uplink no), two-of-two (uplink yes), one receiver (same as today),
  preview drops not touching full counters. `KeyframePolicy` join: served next call, coalesced within 100 ms, does not
  reset the trouble gap.
- Request parsing: attributes, missing attributes, both streams.
- Link test (`tests/link_test.cpp`): two full receivers, one stalled (not reading), in both connection orders; the
  healthy one keeps 100% bitrate (`SenderStats::bitratePercent`) and receives continuously. Audio-only connection:
  `framesIdle` rises, no video coded.
- libomtnet: preview routing with `PreviewRunning` true/false (existing `tests/transport-backpressure` harness or a
  libomtnet test).
- Measure: `scripts\measure.ps1` discarded-at-join, expected well under the 11-19 frames recorded 2026-11-03.
- Windows and Linux test suites green (`scripts\test.ps1`, `scripts/test.sh`).

## Decisions from the builder check (author's calls, 2026-12-18)

1. **A join is sent once.** The receiver sends `Reason="join"` only on its **first** ask of a stream session (new
   receiver, `restartStream`, `setPreview`); every later ask in that session is `loss`, under the normal back-off. So a
   receiver that never gets its keyframe cannot force a keyframe every 200 ms (anti-goal). Join state lives in the
   receiver; the sender cannot tell connections apart in `omt_send_receive`. Count-based joins from `hasReceivers`
   (older receivers) are once per count rise, as today.
2. **Other readers of `omt.FramesDropped`.** `sendCoded` (relay) forwards upstream when **any** connection's drops
   rise (full + preview sum). `SenderStats::framesDropped` becomes the sum over all video connections (truthful;
   update tests that assert the old first-channel value). VMX `sendFull` is unchanged (no HX policy there).
3. **Preview not running = preview receivers are full receivers.** While the preview flag is off, preview-classified
   connections receive the full stream, so `ReceiverCongestion` counts their drops as full drops and includes them in
   the uplink majority, and the sender treats their `Stream="preview"` requests as full-stream requests.
   `ReceiverCongestion` therefore takes the current preview-running flag as an input.
4. **Class flip keeps the baseline**: a connection's drops accrue to its current class; only a new id is a baseline.
   A new connection counts in the majority denominator at once, as not troubled.
5. **Drop semantics.** The per-channel drop counter is the existing `statistics.FramesDropped` (send pool full or
   oversize). The `transport-backpressure` harness already shows a non-reading subscriber produces sender-visible
   drops (pool exhaustion), so the stalled-receiver link test asserts drops on the stalled connection and none on the
   healthy one. The libomtnet pin is `d7d9245`, the commit the telemetry patch targets; no rebase needed.
6. **Join target.** At 60 fps, discarded-at-join should be **≤ 6 frames** (100 ms) on one PC. Reported, not
   merge-blocking. The receiver's first ask is already immediate (`lastAsk` starts empty); no change to `ask()`.
7. **omtplugin.** Remove only the periodic countdown (`OBSOutput.cs:544-547`, the field at `:109`, and the reset at
   `:510`); **keep** the keyframe at output start (`:509`). The new libomt exports are used only by omthx C++; no
   managed P/Invoke or plugin binding changes.

## Left to the builder

- Exact names, struct layout, where `ReceiverCongestion` is called (once per coded frame is the expected place).
- How the receiver tracks "first keyframe admitted" (an existing flag such as `waiting` may suffice).
- Whether the libomtnet routing test uses the backpressure harness or a new small test.
- Submodules are not initialised in the worktree: `git submodule update --init` first. libomtnet/libomt changes are
  commits in those forks; the OMT-HX commit bumps the submodule pins.
