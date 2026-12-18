# HX Receiver Isolation Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** An HX sender reads drops per video connection, keeps healthy receivers at full quality while one struggles,
serves join keyframes at once, routes preview by an explicit flag, and codes video only for video receivers.

**Architecture:** libomtnet/libomt (forks, submodules) gain a per-connection drop snapshot and a preview-running flag
behind two new C exports. OMT-HX gains three pure, time-injected pieces (`ReceiverCongestion`, a `join` input on
`KeyframePolicy`, keyframe request tag build/parse) and wires them into `Sender::Impl` and `Receiver::Impl` in
`src/link.cpp`. omtplugin drops its periodic keyframe.

**Tech Stack:** C++20, doctest, FFmpeg; C# (.NET 8 Native AOT for libomt, .NET 10 for the transport harness).

**Spec:** `docs/superpowers/specs/2026-12-18-hx-receiver-isolation-design.md` (read it, including "Decisions from the
builder check"; it wins over this plan where they differ).

**Deviation from the spec's Verification:** the stalled-receiver case is tested in the libomtnet transport harness
(Task 1 Step 5: drops land only on the stalled connection, both orders) plus `ReceiverCongestion` unit tests (Task 2:
one of two dropping never reaches the governor), not as a C++ link test: a non-reading subscriber needs a raw socket
speaking OMT's framing, which the C# harness already has.

## Global Constraints

- Policy B: a single struggling receiver never lowers the bitrate; the governor steps down only when **more than half**
  of the current full connections dropped within the last **2 s** (`kWindowMs = 2000`).
- No more keyframes than today's back-off: trouble gap 200 ms doubling to 2 s (`KeyframePolicy::kMinGapMs/kMaxGapMs`).
- Join coalescing window `kJoinCoalesceMs = 100`.
- A receiver sends `Reason="join"` only on the first ask of a stream session; later asks are `loss`.
- Request tag: `<OMTHX Keyframe="true" Stream="full|preview" Reason="join|loss" />`; old tags (no attributes) count
  for both streams as loss.
- No change to the video frame wire format. libomt.dll and omthx ship together; no back-compat with an old libomt.
- One full receiver and no preview: behaviour as today except faster join keyframes.
- Comments follow the repo style: plain sentences saying what and why; mark deliberate shortcuts `ponytail:`.
- Windows: `scripts\test.ps1` (`-Filter "<test case>"` runs one case). Linux: `bash scripts/test.sh` (WSL Ubuntu 24.04).

## Review Focus

1. A receiver connects then flips to preview before any frame (class flip): its drops must move to the preview
   counters without a spurious burst. → Task 2 test "class flip keeps the baseline".
2. Preview encoder fails while preview receivers are connected: they must get the full stream and a keyframe at once,
   not after 1 s. → Task 6 link test "preview receivers fall back to the full stream at once when preview stops".
3. A receiver that never decodes a keyframe (its asks keep coming): keyframes must stay within the back-off.
   → Task 3 test "only one join is served per 100 ms; repeats are loss" + Task 6 receiver tag test.
4. An audio-only connection must not wake the encoder, while a later video receiver does. → Task 5 link test.
5. All connections close mid-run, rows vanish: counters must not jump or go backwards. → Task 2 test
   "vanished connections are forgotten; counters never go down".

---

### Task 1: libomtnet + libomt: per-connection drops and the preview flag

**Files:**
- Worktree setup first: `git submodule update --init --recursive` in the worktree root.
- Modify: `omt/libomtnet/src/OMTChannel.cs` (diagnostic id; snapshot accessor), `omt/libomtnet/src/OMTSend.cs`
  (snapshot list; `PreviewRunning`; `Send()` routing; remove `HX_PREVIEW_HOLD`/`lastHxPreview`).
  Base it on `tests/transport-telemetry/libomtnet-v1.patch`, but the per-row counter is the channel's existing
  `statistics.FramesDropped` (read without resetting anything), not a new rejected counter.
- Modify: `omt/libomt/src/libomt.cs` (two exports; `SendInstance` pass-throughs), `omt/libomt/libomt.h`.
- Modify: `tests/transport-backpressure/Program.cs` (assert per-connection drops and the routing flag).
- Test: `tests/libomt_test.cpp`.

**Interfaces:**
- Produces (libomt.h):
  ```c
  typedef struct OMTConnectionStats { int64_t Id; int64_t FramesDropped; int32_t Preview; int32_t Reserved; } OMTConnectionStats;
  int omt_send_getvideoconnections(omt_send_t* instance, OMTConnectionStats* out, int max);  // returns connected video channels, may exceed max; fills min(max, n)
  void omt_send_setpreview(omt_send_t* instance, int running);
  ```
  C# side uses an explicit `[StructLayout(LayoutKind.Sequential)]` struct with the same four fields in that order.
- Routing: while `PreviewRunning` is true, a non-preview HEVC/H264 frame goes to full channels only; while false, to
  every channel. Preview-flagged HEVC/H264 frames always go to preview channels only. Non-HX frames unchanged.

- [ ] **Step 1: Write the failing test** in `tests/libomt_test.cpp`:
  `TEST_CASE("libomt: per-connection video drops and the preview flag")`
  - `omt_send_create`, one full receiver and one preview receiver via `omt_receive_create(..., OMTReceiveFlags_Preview / _None)`
    with `CompressedOnly`; wait (≤3 s) until `omt_send_getvideoconnections(tx, rows, 4) == 2`.
  - `CHECK` exactly one row has `Preview == 1`, ids differ, `FramesDropped == 0`.
  - `omt_send_setpreview(tx, 1)`; send 5 non-preview HEVC frames (reuse the file's existing HEVC test frame helper);
    `CHECK` the preview receiver gets 0 video frames within 300 ms and the full receiver gets 5.
  - `omt_send_setpreview(tx, 0)`; send 5 more; `CHECK` the preview receiver now gets video frames.
- [ ] **Step 2: Run** `scripts\test.ps1 -Filter "libomt: per-connection video drops and the preview flag"`.
  Expected: build error (unknown `omt_send_getvideoconnections`).
- [ ] **Step 3: Implement** the libomtnet and libomt changes above.
- [ ] **Step 3b (moved from Task 6, controller amendment):** the timer is gone, so the sender must set the flag now or
  the existing preview tests fail. In `src/link.cpp` `Sender::Impl`: add `bool previewRunning = false;` and a helper
  `void setPreviewRunning(bool on)` that calls `omt_send_setpreview(tx, on)` only when the value changes. Call it with
  `true` after `sendPreview` sends a preview frame, and with `false` wherever `previewEncoder` is reset. (Task 6 adds
  the keyframe on the true→false edge.)
- [ ] **Step 4: Run** the same filter. Expected: PASS. Then `scripts\test.ps1 -Filter "*preview*"`: all PASS.
- [ ] **Step 5: Extend the harness** (`tests/transport-backpressure/Program.cs`): after the stalled windows, read the
  per-connection snapshot and `Require` that the stalled connection's drops > 0 and the healthy connection's drops == 0,
  in all three runs. Run:
  `dotnet run --project tests/transport-backpressure/TransportBackpressure.csproj --artifacts-path build/hx02-dotnet -c Release`
  Expected: exits 0, prints per-connection drops.
- [ ] **Step 6: Commit** in each submodule, then the pin bump in OMT-HX:
  ```bash
  git -C omt/libomtnet commit -am "OMT-HX: per-connection video drops; preview routing by an explicit flag"
  git -C omt/libomt commit -am "OMT-HX: omt_send_getvideoconnections and omt_send_setpreview"
  git add omt/libomtnet omt/libomt tests/libomt_test.cpp tests/transport-backpressure/Program.cs
  git commit -m "feat: per-connection video drops and an explicit preview flag in libomt"
  ```

### Task 2: `ReceiverCongestion`

**Files:**
- Modify: `src/codec.h` (declaration next to `BitrateGovernor`), `src/pure.cpp` (definition).
- Test: `tests/pure_test.cpp`.

**Interfaces:**
- Produces:
  ```cpp
  struct ConnectionDrops { int64_t id = 0; bool preview = false; uint64_t dropped = 0; };
  class ReceiverCongestion {
   public:
    static constexpr int64_t kWindowMs = 2'000;
    // Once per coded frame. previewRunning false: preview connections get the full stream, so they count as full.
    void update(int64_t nowMs, std::span<const ConnectionDrops> rows, bool previewRunning);
    uint64_t fullDropped() const;     // monotonic: + new drops on full(-fed) connections
    uint64_t previewDropped() const;  // monotonic: + new drops on preview connections while preview runs
    uint64_t uplinkDropped() const;   // monotonic: + this update's new full drops, only when > half of the full(-fed)
                                      //   connections had a new drop within kWindowMs (including this update)
    uint64_t totalDropped() const;    // monotonic: + all new drops
  };
  ```
- Rules: first sighting of an id is its baseline (no new drops); a row whose count went down is a new baseline; ids
  absent from `rows` are forgotten; a class flip keeps the baseline and later drops go to the new class; a new id counts
  in the majority denominator at once as not troubled.

- [ ] **Step 1: Write the failing tests** (`TEST_CASE` names exact; assertions as listed):
  - `"ReceiverCongestion: a first sighting is a baseline"`: update(0, {{1,false,5}}) → all four counters 0.
  - `"ReceiverCongestion: one of two full receivers dropping is keyframe trouble, not uplink trouble"`:
    rows {1:0, 2:0} at 0; {1:3, 2:0} at 16 → `fullDropped()==3`, `uplinkDropped()==0`, `totalDropped()==3`.
  - `"ReceiverCongestion: both full receivers dropping within 2 s is uplink trouble"`: {1:0,2:0}@0; {1:1,2:0}@100;
    {1:1,2:2}@1500 → `uplinkDropped()==2`; then {1:1,2:2}@1600 (no new drops) → `uplinkDropped()==2`;
    {1:1,2:3}@3700 (1's last drop is >2 s old) → `uplinkDropped()==2`, `fullDropped()==4`.
  - `"ReceiverCongestion: one full receiver behaves as before"`: {1:0}@0; {1:4}@16 → `uplinkDropped()==4`, `fullDropped()==4`.
  - `"ReceiverCongestion: preview drops stay on the preview stream while it runs"`: {1F:0, 2P:0}@0 running;
    {1F:0, 2P:5}@16 running → `previewDropped()==5`, `fullDropped()==0`, `uplinkDropped()==0`.
  - `"ReceiverCongestion: preview receivers count as full while preview is not running"`: {1F:0,2P:0}@0 not running;
    {1F:1,2P:1}@16 not running → `fullDropped()==2`, `uplinkDropped()==2`, `previewDropped()==0`.
  - `"ReceiverCongestion: class flip keeps the baseline"`: {1F:7}@0 running; {1P:7}@16 → all 0; {1P:9}@32 → `previewDropped()==2`.
  - `"ReceiverCongestion: vanished connections are forgotten; counters never go down"`: {1:4}@0; {}@16; {1:6}@32 →
    `totalDropped()==0` (6 is a fresh baseline); {1:2}@48 → `totalDropped()==0`; {1:3}@64 → `totalDropped()==1`.
- [ ] **Step 2: Run** `scripts\test.ps1 -Filter "ReceiverCongestion*"`. Expected: build error.
- [ ] **Step 3: Implement** in `src/pure.cpp`. Per id keep `{baseline, preview, lastDropMs}`; a small vector is enough.
- [ ] **Step 4: Run** the filter. Expected: 8 PASS.
- [ ] **Step 5: Commit** `git commit -am "feat: ReceiverCongestion reads drops per connection"`.

### Task 3: `KeyframePolicy` join

**Files:** Modify `src/codec.h`, `src/pure.cpp` (`KeyframePolicy`). Test: `tests/pure_test.cpp`.

**Interfaces:**
- Produces: `bool KeyframePolicy::next(int64_t nowMs, uint64_t dropped, bool requested, bool urgent = false, bool join = false);`
  and `static constexpr int64_t kJoinCoalesceMs = 100;`
- Semantics: a join is served on this call unless a **join** keyframe was served less than `kJoinCoalesceMs` ago, in
  which case it stays pending and is served at `lastJoinKeyMs + kJoinCoalesceMs`. Otherwise a join keyframe behaves
  like an urgent one: resets `lastKeyMs_`, clears pending trouble, leaves `gapMs_` as it was. Existing callers
  (4 arguments) unchanged.

- [ ] **Step 1: Write the failing tests:**
  - `"KeyframePolicy: a join is served on the next frame, even right after a keyframe"`: next(0)→true;
    next(16,0,false,false,true)→true.
  - `"KeyframePolicy: only one join is served per 100 ms; repeats are loss"`: next(0)→true; join@16→true; join@50→false;
    next(100)→false; next(116)→true (pending join served at 16+100); then
    `requested=true` (loss) @132→false (200 ms trouble gap since 116), @316→true.
  - `"KeyframePolicy: a join leaves the back-off gap as it was"`: drive the gap to 2 s as in the existing back-off test
    (keyframe at 3000); join@3100→true; drop@3110 →false; next(5099,…)→false; next(5100,…)→true (2 s after 3100).
- [ ] **Step 2: Run** `scripts\test.ps1 -Filter "KeyframePolicy*"`. Expected: new tests fail to compile.
- [ ] **Step 3: Implement.** Keep the existing four tests passing unchanged.
- [ ] **Step 4: Run** the filter. Expected: all KeyframePolicy tests PASS.
- [ ] **Step 5: Commit** `git commit -am "feat: KeyframePolicy serves a join at once, one per 100 ms"`.

### Task 4: keyframe request tag

**Files:** Modify `src/codec.h` (replace `kKeyframeRequest` constant with functions), `src/pure.cpp`. Test: `tests/pure_test.cpp`.

**Interfaces:**
- Produces:
  ```cpp
  struct KeyframeAsk { bool full = false; bool preview = false; bool join = false; };
  std::string keyframeRequest(bool preview, bool join);  // <OMTHX Keyframe="true" Stream="preview" Reason="join" />
  bool parseKeyframeRequest(std::string_view metadata, KeyframeAsk& out);  // false: not a request
  ```
  No `Stream` → `full = preview = true`; no `Reason` → `join = false`. Keep the `<OMTHX Keyframe` prefix so old senders match.
- `kKeyframeRequest` is used by `Receiver::Impl::ask` and the relay forwarding path; replace every use (grep).

- [ ] **Step 1: Write the failing test** `"keyframe requests say which stream and why, and old ones mean both streams"`:
  round-trip all four (preview, join) combinations; `parseKeyframeRequest("<OMTHX Keyframe=\"true\" />")` → true,
  full && preview && !join; `parseKeyframeRequest("<OMTHX Echo=\"5\" />")` → false; the built string starts with
  `<OMTHX Keyframe`.
- [ ] **Step 2: Run** `scripts\test.ps1 -Filter "keyframe requests*"`. Expected: build error.
- [ ] **Step 3: Implement**, following `parseEncoder`'s attribute scanning style.
- [ ] **Step 4: Run** the filter, then the whole suite. Expected: PASS (receiver still sends a valid request).
- [ ] **Step 5: Commit** `git commit -am "feat: keyframe requests carry stream and reason"`.

### Task 5: Sender: per-connection congestion and the video-only idle gate

**Files:** Modify `src/link.cpp` (`Sender::Impl`: `hasReceivers`, `sendPicture`, `sendPreview`, `sendCoded`, `stats`),
`include/omthx/omthx.h` (only the `framesDropped` comment: "summed over all video receivers"). Test: `tests/link_test.cpp`.

**Interfaces:**
- Consumes: Task 1 exports; Task 2 `ReceiverCongestion`.
- `Sender::Impl` gets `ReceiverCongestion congestion;`, `bool previewRunning = false;` (last value given to
  `omt_send_setpreview`, set in Task 6), and a helper `void readCongestion(int64_t nowMs)` called once per
  `sendPicture` and per `sendCoded` (replaces the `omt_send_getvideostatistics` read for drops).
- Replacements: governor ← `uplinkDropped()`; `policy` ← `fullDropped()`; `previewPolicy` ← `previewDropped()`;
  `sendCoded` forward trigger ← `totalDropped()` rising; `SenderStats::framesDropped` ← `totalDropped()`.
- `hasReceivers`: `receivers` = `omt_send_previewconnections + omt_send_fullconnections` (drop the
  `omt_send_connections` call). Update the member comment ("Any connection counts" → video connections).

- [ ] **Step 1: Write the failing test** `"an audio-only connection does not wake an HX sender's video"`:
  HX sender + `Pump`; open `omt_receive_create(addr, OMTFrameType_Audio, OMTPreferredVideoFormat_UYVYorUYVA, OMTReceiveFlags_None)`
  directly; wait 500 ms; `CHECK(sender.stats().framesSent == 0)`, `CHECK(sender.stats().framesIdle > 0)`,
  `CHECK_FALSE(sender.hasReceivers())`; then a normal `Receiver` gets a picture within 3 s (`receiveSome`).
- [ ] **Step 2: Run** `scripts\test.ps1 -Filter "an audio-only connection*"`. Expected: FAIL (`framesSent > 0`).
- [ ] **Step 3: Implement** the replacements and the idle-gate change.
- [ ] **Step 4: Run** the filter, then `scripts\test.ps1` (whole suite). Expected: all PASS, including
  `"a healthy HX link leaves the sender's bitrate at 100 %"` and `"an HX relay passes coded frames on, and keyframe requests back"`.
- [ ] **Step 5: Commit** `git commit -am "feat: the HX sender reads drops per receiver and idles without video receivers"`.

### Task 6: Join and loss requests end to end; preview flag

**Files:** Modify `src/link.cpp` (`Receiver::Impl::ask`, `restartStream`, `Receiver::setPreview`, constructor;
`Sender::Impl::askedForKeyframe`, `hasReceivers`'s `joined`, `sendPicture`, `sendPreview`, `skipVideo`). Test: `tests/link_test.cpp`.

**Interfaces:**
- Consumes: Task 3 `next(..., join)`, Task 4 tag functions, Task 1 `omt_send_setpreview`.
- Receiver: `bool joinSent = false;` reset in the constructor, `restartStream()` and `setPreview()`. `ask()` sends
  `keyframeRequest(currentPreview, !joinSent)` then sets `joinSent = true`.
- Sender: `askedForKeyframe()` returns `KeyframeAsk` per stream, OR-ed over all messages this call
  (`struct { KeyframeAsk full, preview; }` or equivalent). While `!previewRunning`, preview asks are full asks.
  Count-based `joined` (older receivers) feeds `join` for both streams instead of `urgent`. App requests stay `urgent`.
- Preview flag: call `omt_send_setpreview(tx, 1)` after the preview encoder's first `omt_send` of a preview frame;
  call `omt_send_setpreview(tx, 0)` wherever `previewEncoder` is reset (no preview receivers, refused, idle close,
  failure) and, when it was 1, set `appKeyframe = true` so preview receivers now on the full stream get a keyframe.
  Only call when the value changes.

- [ ] **Step 1: Write the failing tests:**
  - `"a receiver joining a busy HX source discards at most 6 frames"`: 1280x720@60 HX sender, `Pump`, one receiver
    reading 60 frames; then a second `Receiver`, `receiveSome(second, …, 30, 5) == 30`;
    `CHECK(second.stats().framesDiscarded <= 6)`; `MESSAGE` the count.
  - `"preview receivers fall back to the full stream at once when preview stops"`: HX sender with
    `OMTHX_TEST_PREVIEW_REFUSED`-style hook if one exists (grep `OMTHX_TEST_`), otherwise force preview off by making the
    preview encoder fail through the existing test hook used for `previewRefused`; a preview `Receiver` must get a picture
    within 300 ms of the preview stopping. If no hook exists, add `OMTHX_TEST_PREVIEW_REFUSED=1` read at
    `sendPreview`'s open, following the existing `OMTHX_TEST_GPU_DECODE_REFUSED` pattern.
  (Repeated asks staying within the back-off is pinned by Task 3's "repeats are loss" test plus `joinSent`; no
  timing-sensitive link test for it.)
- [ ] **Step 2: Run** `scripts\test.ps1 -Filter "*join*"` and `-Filter "preview receivers fall back*"`. Expected: FAIL.
- [ ] **Step 3: Implement.**
- [ ] **Step 4: Run** the whole suite. Expected: all PASS, including the existing preview tests and
  `"a receiver that comes back to a warm HX sender gets a keyframe at once"`.
- [ ] **Step 5: Commit** `git commit -am "feat: join keyframes at once, per-stream requests, explicit preview routing"`.

### Task 7: omtplugin: no periodic keyframe

**Files:** separate repo `F:\Coding\BreadMedia\omtplugin`, worktree
`F:\Coding\BreadMedia\.worktrees\omtplugin-no-periodic-keyframe` on branch `feat/no-periodic-keyframe` from `master`.
Modify `src/OBSOutput.cs`: delete the field at `:109`, the reset at `:510`, and the block at `:543-547`. Keep the
`NativeOmthx.SenderKeyframe(hxSender)` at output start (`:509`).

- [ ] **Step 1:** Make the change; `grep -n hxKeyframeCountdown src/OBSOutput.cs` returns nothing; `SenderKeyframe`
  appears once.
- [ ] **Step 2:** Build: `build\buildwinx64.cmd` (builds OMT-HX from the sibling checkout, then the plugin). Expected: success.
- [ ] **Step 3: Commit** `git commit -am "fix: the HX output no longer forces a keyframe every 2 s"`.

### Task 8: Verify, measure, merge prep

- [ ] **Step 1:** Windows `scripts\test.ps1`: all PASS. Linux (WSL Ubuntu 24.04) `bash scripts/test.sh`: all PASS.
- [ ] **Step 2:** `scripts\measure.ps1 -Seconds 15`; record discarded-at-join and bitrate rows in `docs/MEASUREMENTS.md`
  under a new dated section `## 2026-12-xx: receiver isolation`, stating the ≤ 6 frame target and the result.
- [ ] **Step 3:** Transport harness (Task 1 Step 5 command): exits 0.
- [ ] **Step 4:** Submodule commits must reach the main checkout before merge: push the libomtnet and libomt branches to
  their fork remotes (ask the user first; outward-facing), or `git -C ../../OMT-HX/omt/libomtnet fetch <worktree submodule path>`.
- [ ] **Step 5: Commit** `git commit -am "docs: measurements after receiver isolation"`.
