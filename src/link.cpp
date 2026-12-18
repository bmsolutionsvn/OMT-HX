// The only file that calls libomt. Everything OMT-specific stays here (roadmap R12).
#include "codec.h"

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>

extern "C" {
#include <libavutil/frame.h>
}

#include <libomt.h>
#include <vmxcodec.h>

namespace omthx {
namespace {
using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

bool envSet(const char* name) {  // set and not empty
  const char* value = std::getenv(name);
  return value && *value;
}

void checkBgra(const VideoFormat& f, std::span<const uint8_t> bgra) {
  if (f.width <= 0 || f.height <= 0 || bgra.size() != static_cast<size_t>(f.width) * f.height * 4)
    throw std::invalid_argument("bgra must be width * height * 4 bytes");
}

OMTMediaFrame videoHeader(const VideoFormat& fmt, int64_t timestamp) {
  OMTMediaFrame f = {};
  f.Type = OMTFrameType_Video;
  f.Timestamp = timestamp;
  f.Width = fmt.width;
  f.Height = fmt.height;
  f.FrameRateN = fmt.fpsN;
  f.FrameRateD = fmt.fpsD;
  f.AspectRatio = static_cast<float>(fmt.width) / static_cast<float>(fmt.height);
  f.ColorSpace = OMTColorSpace_BT709;
  return f;
}

OMTVideoFlags alphaFlags(const VideoFormat& fmt, bool premultiplied) {
  int flags = 0;
  if (fmt.alpha) flags |= OMTVideoFlags_Alpha;
  if (fmt.alpha && premultiplied) flags |= OMTVideoFlags_PreMultiplied;
  return static_cast<OMTVideoFlags>(flags);
}

VideoFormat formatOf(const OMTMediaFrame* f) {
  return VideoFormat{f->Width, f->Height, f->FrameRateN, f->FrameRateD, (f->Flags & OMTVideoFlags_Alpha) != 0};
}

std::string_view metadataOf(const OMTMediaFrame* f) {
  if (!f->FrameMetadata || f->FrameMetadataLength <= 0) return {};
  return std::string_view(static_cast<const char*>(f->FrameMetadata), static_cast<size_t>(f->FrameMetadataLength));
}

// An HX frame's fill access unit and its VMX alpha, which ends the frame; `alpha` says which kind of frame it is.
// False for an alpha length that leaves no room for the fill.
bool splitFrame(const OMTMediaFrame* f, std::span<const uint8_t> data, std::span<const uint8_t>& fill,
                std::span<const uint8_t>& vmx, AlphaPart& alpha) {
  alpha = parseAlpha(metadataOf(f));
  if (alpha.bytes >= data.size()) return false;
  fill = data.first(data.size() - alpha.bytes);
  vmx = data.last(alpha.bytes);
  return true;
}

// An app's NV12 output is always full range: a limited-range decoder picture is stretched into `stretched`.
void fullRangePlanes(const VideoFormat& f, const Nv12& in, Nv12& stretched, const uint8_t*& y, const uint8_t*& uv) {
  if (in.fullRange) {
    y = in.y.data();
    uv = in.uv.data();
    return;
  }
  copyNv12(f, in.y.data(), in.width, in.uv.data(), in.width, false, stretched);
  y = stretched.y.data();
  uv = stretched.uv.data();
}

// unpackUyvy takes full-range NV12, so a limited-range picture is stretched first.
void unpackUyvyFullRange(const VideoFormat& f, const Nv12& in, Nv12& stretched, std::vector<uint8_t>& uyva,
                         const uint8_t* alpha) {
  if (in.fullRange) {
    unpackUyvy(f, in, uyva, alpha);
    return;
  }
  copyNv12(f, in.y.data(), in.width, in.uv.data(), in.width, false, stretched);
  unpackUyvy(f, stretched, uyva, alpha);
}
}  // namespace

// ---------------------------------------------------------------- Sender

struct Sender::Impl {
  // One picture's VMX alpha, waiting for the fill encoder's packet of the same picture.
  struct PendingAlpha {
    std::shared_ptr<const std::vector<uint8_t>> coded;  // this picture's VMX alpha, or the last one it repeats
    bool repeats = false;                               // the same plane as the picture before
  };

  Mode mode = Mode::Hx;
  Quality quality = Quality::Medium;
  Codec codec = Codec::Hevc;
  omt_send_t* tx = nullptr;
  VideoFormat format;          // what the encoder was opened for
  bool encoderFullRange = true;  // the fill encoder's bitstream range
  int encoderPercent = 100;
  bool vmxAlpha = false;       // with alpha: the GPU codes the fill alone and VMX codes alpha
  const void* gpuKey = nullptr;  // and the D3D11 frames context it takes pictures from, or null
  RetryGate gpuRefused;   // no GPU encoder took D3D11 pictures: they go through memory, retried after a delay
  RetryGate uyvyRefused;  // the UYVY conversion or its encoder refused: UYVY goes through packUyvy, retried after a delay
  bool uyvyGpu = true;         // read once from OMTHX_NO_GPU_UYVY: when set, UYVY keeps the CPU path
  std::unique_ptr<Encoder> encoder;            // the fill, or the stacked picture
  std::unique_ptr<AlphaEncoder> alphaEncoder;  // VMX alpha, or null
  Packer packer;
  Nv12 picture;
  std::vector<uint8_t> alphaPlane;  // this picture's alpha, width * height
  std::vector<uint8_t> lastAlpha;   // the last alpha coded, to skip coding a plane that did not change
  std::shared_ptr<const std::vector<uint8_t>> lastCoded;  // and its VMX bytes, which keyframes repeat
  std::deque<PendingAlpha> alphas;  // one per picture the encoder still holds, in step with `stamps`
  std::vector<uint8_t> uyva;  // Full: a UYVA picture whose alpha plane did not follow its UYVY plane
  std::vector<uint8_t> gpuUyva;  // Full: a Gpu picture copied to memory
  KeyframePolicy policy;
  ReceiverCongestion congestion;
  std::vector<OMTConnectionStats> videoConnections;
  std::vector<ConnectionDrops> drops;
  void readCongestion(int64_t nowMs);
  // Lower the full stream's bitrate only when most receivers on it are losing frames.
  BitrateGovernor governor;
  IdleGate gate;  // send only while a receiver is connected
  std::atomic<bool> appKeyframe{false};
  std::atomic<bool> forward{false};  // sendCoded: a receiver asked for a keyframe
  bool lastFrameCoded = false;       // the last video frame sent was coded, not a picture
  std::deque<int64_t> stamps;  // timestamps of pictures the encoder still holds
  uint64_t seq = 0;            // number of the next coded frame, carried in its metadata
  std::string seqMeta;
  std::vector<uint8_t> payload;  // the fill's packet with its VMX alpha after it
  Clock::time_point start = Clock::now();
  std::deque<std::pair<int64_t, Clock::time_point>> sentAt;  // recent frames' timestamps and send times, for echoes
  std::mutex statsMutex;
  SenderStats stats;
  // Cache the video connection counts since the gate asks every frame.
  std::mutex receiversMutex;                     // one refresh at a time, so a stale count cannot outlive a fresh one
  int64_t receiversCheckedMs = -1;               // -1: never read, so the first call always counts
  int receivers = 0;
  // Video receivers of the preview stream and of the full one, refreshed with `receivers`.
  std::atomic<int> previewReceivers{0}, fullReceivers{0};
  // Older receivers do not say they are joining. A rising count asks for a keyframe on both streams.
  // ponytail: a leave and a join inside one 100 ms refresh cancel out for those receivers.
  std::atomic<bool> joined{false};
  // When the app handed this frame over, before any packing or encoding: the round trip covers the whole path.
  void noteSent(int64_t timestamp, Clock::time_point handedOver = Clock::now()) {
    sentAt.emplace_back(timestamp, handedOver);
    if (sentAt.size() > 600) sentAt.pop_front();  // ten seconds at 60 fps: far longer than any reply takes
  }
  // Preview: a second, smaller stream, coded only while a receiver asks for it (libomt routes the frames).
  std::unique_ptr<Encoder> previewEncoder;
  bool previewRunning = false;
  void setPreviewRunning(bool on) {
    if (previewRunning == on) return;
    omt_send_setpreview(tx, on);
    previewRunning = on;
    if (!on && previewReceivers > 0) appKeyframe = true;  // they now take the full stream and need its keyframe
  }
  // A count-based join (older receivers say nothing) waits this long, and is dropped when an explicit join comes:
  // a new receiver both raises the count and asks, and serving both would cost two keyframes 100 ms apart.
  static constexpr int64_t kCountJoinDelayMs = 150;
  int64_t countJoinDueMs = -1;
  int64_t lastExplicitJoinMs = -1'000'000;
  VideoFormat previewSource;  // the format it was opened for
  RetryGate previewRefused;  // preview receivers get the full stream instead, until the path is retried after a delay
  KeyframePolicy previewPolicy;
  Shrinker shrinker;
  Nv12 small, gpuCopy;
  // A GPU picture's preview is shrunk and coded in video memory: copying a 4K picture to memory to shrink it took
  // about 30 ms on a GTX 1650. Once that fails the picture is copied whole after all, and the path is retried later.
  std::unique_ptr<GpuShrinker> gpuShrinker;
  GpuPicture smallGpu;
  const void* previewKey = nullptr;  // the frames context the preview encoder takes pictures from, or null
  bool previewFullRange = true;  // the preview encoder's bitstream range
  RetryGate previewGpuRefused;
  std::unique_ptr<BgraToNv12> bgraToNv12;  // sendVideoD3D11, made on first use
  std::unique_ptr<UyvyToNv12> uyvyToNv12;  // sendVideoUyvy, made on first use
  std::deque<int64_t> previewStamps;
  uint64_t previewSeq = 0;
  std::string previewMeta;

  // vmx: code alpha, when the format has it and VMX takes its size, with VMX rather than stacked under the fill.
  void openEncoder(const VideoFormat& fmt, bool vmx, AVBufferRef* gpuFrames = nullptr, bool fullRange = true);
  struct StreamRequests {
    bool loss = false;
    bool join = false;
    void add(bool joining) {
      if (joining) join = true;
      else loss = true;
    }
  };
  struct Requests {
    StreamRequests full, preview;
    bool any() const { return full.loss || full.join || preview.loss || preview.join; }
  };
  Requests askedForKeyframe();
  // True while a full or preview video receiver is connected, refreshed at most every 100 ms.
  bool hasReceivers();
  // True when every video receiver takes the preview stream and it is coded: libomt then sends full HX frames to
  // nobody, so the full stream is not coded either. Not while preview coding fails: those receivers get the full one.
  bool fullUnwanted() const {
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    return mode == Mode::Hx && !previewRefused.closed(nowMs) && previewReceivers > 0 && fullReceivers == 0;
  }
  // True when this video frame is not coded or sent: nobody is connected, or the encoder just closed. Also
  // re-arms the keyframe policies when a receiver comes back, so the next frame is a keyframe.
  bool skipVideo();
  // Codes `picture`, or `gpu` when set, with `alphaPlane` when alpha goes by VMX, and sends what comes back.
  void sendPicture(const VideoFormat& fmt, int64_t timestamp, Clock::time_point t0, OMTMediaFrame& f,
                   const AVFrame* gpu = nullptr, bool fullRange = true);
  // The same picture to the preview stream, when a receiver wants it. Its failure never stops the full stream.
  void sendPreview(const VideoFormat& fmt, int64_t timestamp, int64_t nowMs, StreamRequests requests, bool urgent,
                   const AVFrame* gpu, bool fullRange);
  // The Hx send of a Gpu picture. The caller has gated the frame; t0 is when it was handed over, before any conversion.
  void sendGpu(const VideoFrame& frame, Clock::time_point t0);
  // The Full sends of UYVY rows and of a Gpu picture. The caller has gated the frame.
  void sendFullUyvy(const VideoFormat& fmt, const uint8_t* uyvy, int stride, const uint8_t* alpha, int alphaStride,
                    bool premultiplied, int64_t timestamp);
  void sendFullGpu(const VideoFrame& frame);
  void fellBack(std::string_view path, const char* what) {
    std::lock_guard lock(statsMutex);
    stats.lastFallback = std::string(path) + ": " + what;
  }
  void sendFull(OMTMediaFrame& f) {  // libomt encodes VMX itself
    lastFrameCoded = false;
    askedForKeyframe();  // VMX frames are all keyframes: this only reads the receivers' echoes
    readCongestion(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());  // stats
    noteSent(f.Timestamp);  // before omt_send, which codes VMX
    omt_send(tx, &f);
    std::lock_guard lock(statsMutex);
    ++stats.framesSent;
  }
};

// Opens the encoders for this format and source of pictures, or keeps the ones already open for them.
void Sender::Impl::openEncoder(const VideoFormat& fmt, bool vmx, AVBufferRef* gpuFrames, bool fullRange) {
  const bool sep = fmt.alpha && vmx && vmxAlphaFits(fmt);
  const void* key = gpuFrames ? gpuFrames->data : nullptr;
  // Preview receivers only: no encoder, so its GPU session is free at once. The next full receiver opens a new one,
  // which starts with a keyframe. ponytail: a full receiver that comes and goes costs an encoder open each time.
  const bool unwanted = fullUnwanted();
  if (encoder && fmt == format && sep == vmxAlpha && key == gpuKey && encoderFullRange == fullRange &&
      encoderPercent == governor.percent() && !unwanted) return;
  encoder.reset();  // the old session closes first: a GPU runs only a few at a time
  alphaEncoder.reset();
  stamps.clear();  // the new encoder owes nothing the old one held
  alphas.clear();
  lastAlpha.clear();
  lastCoded.reset();
  vmxAlpha = sep;  // the picture is packed by it even without an encoder, for the preview stream
  if (unwanted) return;
  const int64_t bitrate = sep ? fillBitrate(fmt, quality, codec) : targetBitrate(fmt, quality, codec);
  auto fill = std::make_unique<Encoder>(codec, fmt.width, sep ? fmt.height : codedHeight(fmt), fmt.fpsN, fmt.fpsD,
                                        bitrate * governor.percent() / 100, gpuFrames, fullRange);
  // Alpha quality is not a setting: the plane is small, so it always codes at High.
  if (sep) alphaEncoder = std::make_unique<AlphaEncoder>(fmt.width, fmt.height, Quality::High);
  encoder = std::move(fill);
  format = fmt;
  gpuKey = key;
  encoderFullRange = fullRange;
  encoderPercent = governor.percent();
  policy = KeyframePolicy();  // a new encoder starts with a keyframe
}

// Keep joins separate from loss so a join never counts as trouble for the back-off.
Sender::Impl::Requests Sender::Impl::askedForKeyframe() {
  Requests asked;
  while (OMTMediaFrame* m = omt_send_receive(tx, 0)) {  // messages from receivers
    if (!m->Data || m->DataLength <= 0) continue;
    const std::string_view text(static_cast<const char*>(m->Data), static_cast<size_t>(m->DataLength));
    KeyframeAsk ask;
    if (parseKeyframeRequest(text, ask)) {
      if (ask.full || (ask.preview && !previewRunning)) asked.full.add(ask.join);
      if (ask.preview && previewRunning) asked.preview.add(ask.join);
    }
    if (const size_t at = text.find(kEchoTag); at != std::string_view::npos) {
      const std::string_view digits = text.substr(at + sizeof(kEchoTag) - 1);
      int64_t ts = 0;
      if (std::from_chars(digits.data(), digits.data() + digits.size(), ts).ec != std::errc()) continue;
      for (auto it = sentAt.rbegin(); it != sentAt.rend(); ++it) {
        if (it->first != ts) continue;
        const double rtt = msSince(it->second);
        std::lock_guard lock(statsMutex);
        stats.roundTripMs = rtt;
        break;
      }
    }
  }
  return asked;
}

bool Sender::Impl::hasReceivers() {
  const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
  std::lock_guard lock(receiversMutex);
  if (receiversCheckedMs >= 0 && nowMs - receiversCheckedMs < 100) return receivers > 0;
  const int preview = omt_send_previewconnections(tx), full = omt_send_fullconnections(tx);
  if (preview + full > receivers) joined = true;
  receivers = preview + full;
  previewReceivers = preview;
  fullReceivers = full;
  receiversCheckedMs = nowMs;
  return receivers > 0;
}

bool Sender::Impl::skipVideo() {
  const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
  switch (gate.next(nowMs, hasReceivers())) {
    case IdleGate::Step::Send:
      return false;
    case IdleGate::Step::Resume:
      // A fresh policy codes a keyframe at once, past the 200 ms limit; a relay asks its source for one.
      policy = KeyframePolicy();
      previewPolicy = KeyframePolicy();
      governor = BitrateGovernor();  // the bitrate starts at full again
      {
        std::lock_guard lock(statsMutex);
        stats.bitratePercent = governor.percent();
      }
      forward = true;
      return false;
    case IdleGate::Step::SkipAndClose:
      encoder.reset();
      alphaEncoder.reset();
      previewEncoder.reset();
      setPreviewRunning(false);
      previewStamps.clear();
      break;
    case IdleGate::Step::Skip:
      break;
  }
  std::lock_guard lock(statsMutex);
  ++stats.framesIdle;
  return true;
}

void Sender::Impl::readCongestion(int64_t nowMs) {
  // libomt returns the whole count even when the buffer is short. Keep both buffers for the next frame.
  int count;
  for (;;) {
    const int size = static_cast<int>(videoConnections.size());
    count = omt_send_getvideoconnections(tx, videoConnections.data(), size);
    if (count <= size) break;
    videoConnections.resize(count);
  }
  drops.clear();
  for (int i = 0; i < count; ++i) {
    const auto& row = videoConnections[i];
    drops.push_back({row.Id, row.Preview != 0, static_cast<uint64_t>(row.FramesDropped)});
  }
  congestion.update(nowMs, drops, previewRunning);
  std::lock_guard lock(statsMutex);
  stats.framesDropped = congestion.totalDropped();
}

void Sender::Impl::sendPicture(const VideoFormat& fmt, int64_t timestamp, Clock::time_point t0, OMTMediaFrame& f,
                               const AVFrame* gpu, bool fullRange) {
  if (lastFrameCoded) {  // pictures after coded frames: the stream starts over, so this picture is a keyframe
    policy = KeyframePolicy();
    lastFrameCoded = false;
  }
  Requests asked = askedForKeyframe();
  const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
  if (asked.full.join || asked.preview.join) {
    lastExplicitJoinMs = nowMs;
    countJoinDueMs = -1;
  }
  if (joined.exchange(false) && countJoinDueMs < 0 && nowMs - lastExplicitJoinMs > kCountJoinDelayMs)
    countJoinDueMs = nowMs + kCountJoinDelayMs;
  if (countJoinDueMs >= 0 && nowMs >= countJoinDueMs) {
    asked.full.join = asked.preview.join = true;
    countJoinDueMs = -1;
  }
  const bool urgent = appKeyframe.exchange(false);
  noteSent(timestamp, t0);  // t0: when sendVideo* was called, before the pack
  readCongestion(nowMs);
  if (!encoder) {  // preview receivers only (openEncoder): the full stream would go to nobody
    sendPreview(fmt, timestamp, nowMs, asked.preview, urgent, gpu, fullRange);
    return;
  }
  // A bitrate step reopens the encoder on the next frame, at the new bitrate and with a keyframe the slow receiver
  // needs anyway. This frame goes uncoded rather than reopening mid-send.
  if (governor.next(nowMs, congestion.uplinkDropped())) {
    encoder.reset();
    alphaEncoder.reset();
    {
      std::lock_guard lock(statsMutex);
      stats.bitratePercent = governor.percent();
    }
    sendPreview(fmt, timestamp, nowMs, asked.preview, urgent, gpu, fullRange);
    return;
  }
  const bool key = policy.next(nowMs, congestion.fullDropped(), asked.full.loss, urgent, asked.full.join);

  std::vector<Packet> packets;
  PendingAlpha alpha;
  if (alphaEncoder) {
    // A plane that did not change is not coded again: the frame says so and carries none.
    alpha.repeats = lastCoded && alphaPlane == lastAlpha;
    try {
      if (alpha.repeats) {
        alpha.coded = lastCoded;
        packets = gpu ? encoder->encodeGpu(gpu, key) : encoder->encode(picture, key);
      } else {
        // VMX codes alpha on the CPU while the GPU codes the fill; it takes about a millisecond for 1080p.
        auto coded = std::make_shared<std::vector<uint8_t>>();
        auto job = std::async(std::launch::async, [&] { alphaEncoder->encode(alphaPlane.data(), fmt.width, *coded); });
        try {
          packets = gpu ? encoder->encodeGpu(gpu, key) : encoder->encode(picture, key);
        } catch (...) {
          job.wait();
          throw;
        }
        job.get();
        alpha.coded = coded;
        lastCoded = std::move(coded);
        lastAlpha.swap(alphaPlane);  // alphaPlane is filled again for the next picture
      }
    } catch (...) {
      encoder.reset();  // the fill encoder may hold a picture whose alpha is lost: start both again
      alphaEncoder.reset();
      throw;
    }
  } else {
    try {
      packets = gpu ? encoder->encodeGpu(gpu, key) : encoder->encode(picture, key);
    } catch (...) {
      // A packet taken before the failed send is lost, so the stream must start over.
      encoder.reset();
      throw;
    }
  }
  stamps.push_back(timestamp);  // after encode, so a throw leaves the deques unchanged
  if (alphaEncoder) alphas.push_back(std::move(alpha));
  const double encodeMs = msSince(t0);

  f.Codec = static_cast<OMTCodec>(codecTag(codec));
  f.Flags = static_cast<OMTVideoFlags>(fmt.alpha ? (OMTVideoFlags_Alpha | OMTVideoFlags_PreMultiplied) : 0);
  // Also goes on the wire, so a receiver can say what is encoding the picture it shows.
  const std::string encoderName =
      encoder->name() + (gpu ? " (d3d11)" : "") + (alphaEncoder ? " + vmx alpha" : "");
  uint64_t sent = 0, keyframes = 0;
  for (Packet& p : packets) {
    const uint64_t n = seq++;  // numbered even when not sent, so the receiver sees the loss
    if (stamps.empty()) continue;
    f.Timestamp = stamps.front();
    stamps.pop_front();
    AlphaPart part;
    f.Data = p.data.data();
    f.DataLength = static_cast<int>(p.data.size());
    if (!alphas.empty()) {
      const PendingAlpha a = std::move(alphas.front());
      alphas.pop_front();
      // A keyframe always carries its alpha, so a receiver can start from it.
      if (a.repeats && !p.keyframe) {
        part.repeats = true;
      } else {
        part.bytes = a.coded->size();
        payload.assign(p.data.begin(), p.data.end());
        payload.insert(payload.end(), a.coded->begin(), a.coded->end());
        f.Data = payload.data();
        f.DataLength = static_cast<int>(payload.size());
      }
    }
    seqMeta = seqMetadata(n, part, false, encoderName);
    f.FrameMetadata = seqMeta.data();
    f.FrameMetadataLength = static_cast<int>(seqMeta.size() + 1);  // with the terminating null
    omt_send(tx, &f);
    ++sent;
    keyframes += p.keyframe ? 1 : 0;
  }
  {
    std::lock_guard lock(statsMutex);
    stats.encoder = encoderName;
    stats.framesSent += sent;
    stats.keyframes += keyframes;
    stats.lastEncodeMs = encodeMs;
  }
  sendPreview(fmt, timestamp, nowMs, asked.preview, urgent, gpu, fullRange);
}

void Sender::Impl::sendPreview(const VideoFormat& fmt, int64_t timestamp, int64_t nowMs, StreamRequests requests,
                               bool urgent, const AVFrame* gpu, bool fullRange) {
  if (previewRefused.closed(nowMs) || previewReceivers <= 0) {
    previewEncoder.reset();  // frees its GPU session; the next preview receiver starts a new one, with a keyframe
    setPreviewRunning(false);
    previewStamps.clear();
    return;
  }
  const uint64_t dropped = congestion.previewDropped();
  const VideoFormat pf = previewFormat(fmt);
  // The preview encoder for this source, taking pictures from `frames` (null: from memory).
  auto open = [&](AVBufferRef* frames) {
    // The test can refuse a running encoder too, while receivers are watching its preview.
    if (envSet("OMTHX_TEST_PREVIEW_REFUSED")) throw std::runtime_error("OMTHX_TEST_PREVIEW_REFUSED is set");
    const void* key = frames ? frames->data : nullptr;
    if (previewEncoder && fmt == previewSource && key == previewKey && previewFullRange == fullRange) return;
    previewEncoder.reset();
    setPreviewRunning(false);
    previewStamps.clear();
    previewEncoder = std::make_unique<Encoder>(codec, pf.width, pf.height, pf.fpsN, pf.fpsD,
                                               targetBitrate(pf, quality, codec), frames, fullRange);
    previewSource = fmt;
    previewKey = key;
    previewFullRange = fullRange;
    previewPolicy = KeyframePolicy();
  };
  try {
    std::vector<Packet> packets;
    bool onGpu = gpu && !previewGpuRefused.closed(nowMs) && Readback::accepts(gpu);
    if (onGpu) {
      try {
        if (!gpuShrinker) gpuShrinker = std::make_unique<GpuShrinker>();
        gpuShrinker->shrink(gpu, fmt.width, fmt.height, pf.width, pf.height, smallGpu);
        open(smallGpu.frame->hw_frames_ctx);
        const bool key = previewPolicy.next(nowMs, dropped, requests.loss, urgent, requests.join);
        packets = previewEncoder->encodeGpu(smallGpu.frame, key);
        previewGpuRefused.succeed();
      } catch (const std::exception& e) {
        previewGpuRefused.fail(nowMs);  // the picture is copied whole and the GPU path is retried later
        onGpu = false;
        gpuShrinker.reset();
        previewEncoder.reset();  // the next one starts with a keyframe
        setPreviewRunning(false);
        fellBack("preview on the gpu", e.what());
      }
    }
    if (!onGpu) {
      open(nullptr);
      if (gpu && !downloadNv12(gpu, gpuCopy)) throw std::runtime_error("cannot copy the picture from video memory");
      shrinker.shrink(gpu ? gpuCopy : picture, fmt.width, fmt.height, pf.width, pf.height, small);
      const bool key = previewPolicy.next(nowMs, dropped, requests.loss, urgent, requests.join);
      packets = previewEncoder->encode(small, key);
    }
    previewStamps.push_back(timestamp);
    const std::string encoderName = previewEncoder->name() + (onGpu ? " (d3d11)" : "");
    // Like a VMX preview, the frame carries the source's size and flags with Preview set (libomt routes by it):
    // a probe reads the source from it. The receiver takes the picture's size from the decoder, without alpha.
    OMTMediaFrame f = videoHeader(fmt, 0);
    f.Codec = static_cast<OMTCodec>(codecTag(codec));
    f.Flags = static_cast<OMTVideoFlags>(OMTVideoFlags_Preview |
                                         (fmt.alpha ? (OMTVideoFlags_Alpha | OMTVideoFlags_PreMultiplied) : 0));
    for (Packet& p : packets) {
      const uint64_t n = previewSeq++;
      if (previewStamps.empty()) continue;
      f.Timestamp = previewStamps.front();
      previewStamps.pop_front();
      f.Data = p.data.data();
      f.DataLength = static_cast<int>(p.data.size());
      previewMeta = seqMetadata(n, {}, true, encoderName);
      f.FrameMetadata = previewMeta.data();
      f.FrameMetadataLength = static_cast<int>(previewMeta.size() + 1);
      omt_send(tx, &f);
      setPreviewRunning(true);
    }
    previewRefused.succeed();
  } catch (const std::exception& e) {
    previewEncoder.reset();
    setPreviewRunning(false);
    previewStamps.clear();
    previewRefused.fail(nowMs);
    fellBack("preview", e.what());
  }
}

void Sender::Impl::sendGpu(const VideoFrame& frame, Clock::time_point t0) {
  const VideoFormat& fmt = frame.format;
  const AVFrame* pic = frame.gpu->frame;
  const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
  const std::vector<uint8_t>* alpha = fmt.alpha ? frame.gpu->alpha.get() : nullptr;
  const bool vmx = alpha != nullptr;  // otherwise alpha, if any, is stacked under the fill
  // Alpha is coded the way the picture holds it, by VMX or stacked, so nothing is re-packed.
  OMTMediaFrame f = videoHeader(fmt, frame.timestamp);
  bool sent = false;
  if (frame.gpu->inVideoMemory() && !gpuRefused.closed(nowMs)) {
    try {
      openEncoder(fmt, vmx, pic->hw_frames_ctx, frame.fullRange);
    } catch (const std::runtime_error& e) {
      gpuRefused.fail(nowMs);  // no GPU encoder takes D3D11 pictures: through memory, retried after a delay
      fellBack("d3d11 encode", e.what());
    }
    if (!gpuRefused.closed(nowMs)) {
      if (vmxAlpha) alphaPlane.assign(alpha->begin(), alpha->end());
      sendPicture(fmt, frame.timestamp, t0, f, pic, frame.fullRange);
      gpuRefused.succeed();
      sent = true;
    }
  }
  if (!sent) {  // through memory; the picture is already packed as the encoder wants it, premultiplied
    if (!downloadNv12(pic, picture)) throw std::runtime_error("cannot copy the picture from video memory");
    // Download preserves the sample values, so keep the same range signaling.
    openEncoder(fmt, vmx, nullptr, frame.fullRange);
    if (vmxAlpha) alphaPlane.assign(alpha->begin(), alpha->end());
    sendPicture(fmt, frame.timestamp, t0, f, nullptr, frame.fullRange);
  }
}

void Sender::Impl::sendFullUyvy(const VideoFormat& fmt, const uint8_t* uyvy, int stride, const uint8_t* alpha,
                                int alphaStride, bool premultiplied, int64_t timestamp) {
  OMTMediaFrame f = videoHeader(fmt, timestamp);
  const size_t plane = static_cast<size_t>(stride) * fmt.height;
  f.Flags = alphaFlags(fmt, premultiplied);
  f.Codec = fmt.alpha ? OMTCodec_UYVA : OMTCodec_UYVY;
  f.Stride = stride;
  f.Data = const_cast<uint8_t*>(uyvy);
  f.DataLength = static_cast<int>(plane);
  if (fmt.alpha) {
    // libvmx reads the alpha plane from Data + Stride * Height, rows Stride / 2 apart.
    if (alpha != uyvy + plane || stride % 2 || alphaStride != stride / 2) {
      const size_t row = static_cast<size_t>(fmt.width) * 2;
      uyva.resize(row * fmt.height * 3 / 2);
      for (int r = 0; r < fmt.height; ++r) {
        std::memcpy(uyva.data() + r * row, uyvy + static_cast<size_t>(r) * stride, row);
        std::memcpy(uyva.data() + row * fmt.height + r * row / 2, alpha + static_cast<size_t>(r) * alphaStride,
                    row / 2);
      }
      f.Stride = static_cast<int>(row);
      f.Data = uyva.data();
    }
    f.DataLength = f.Stride * fmt.height * 3 / 2;
  }
  sendFull(f);
}

void Sender::Impl::sendFullGpu(const VideoFrame& frame) {
  const VideoFormat& fmt = frame.format;
  const size_t w = static_cast<size_t>(fmt.width), h = static_cast<size_t>(fmt.height);
  const std::vector<uint8_t>* alpha = fmt.alpha ? frame.gpu->alpha.get() : nullptr;
  if (!downloadNv12(frame.gpu->frame, picture)) throw std::runtime_error("cannot copy the picture from video memory");
  unpackUyvyFullRange(fmt, picture, gpuCopy, gpuUyva, alpha ? alpha->data() : nullptr);
  const uint8_t* p = gpuUyva.data();
  sendFullUyvy(fmt, p, fmt.width * 2, fmt.alpha ? p + w * 2 * h : nullptr, fmt.width, frame.premultiplied,
               frame.timestamp);
}

Sender::Sender(const std::string& name, Mode mode, Quality quality, Codec codec) : d_(std::make_unique<Impl>()) {
  static constexpr OMTQuality kOmtQuality[] = {OMTQuality_Low, OMTQuality_Medium, OMTQuality_High};
  d_->mode = mode;
  d_->quality = quality;
  d_->codec = codec;
  d_->tx = omt_send_create(name.c_str(), kOmtQuality[static_cast<int>(quality)]);
  if (!d_->tx) throw std::runtime_error("cannot create the OMT source \"" + name + "\"");
  d_->uyvyGpu = !envSet("OMTHX_NO_GPU_UYVY");
  // Test hook: stands in for an encoder the default adapter cannot feed, which no test PC can provide for real.
  if (envSet("OMTHX_TEST_GPU_REFUSED")) {
    d_->gpuRefused.latch();
    d_->stats.lastFallback = "d3d11 encode: OMTHX_TEST_GPU_REFUSED is set";
  }
  if (mode == Mode::Full) d_->stats.encoder = "vmx";
}

Sender::~Sender() { omt_send_destroy(d_->tx); }

void Sender::sendVideo(const VideoFormat& fmt, std::span<const uint8_t> bgra, bool premultiplied, int64_t timestamp) {
  checkBgra(fmt, bgra);
  if (d_->skipVideo()) return;
  OMTMediaFrame f = videoHeader(fmt, timestamp);

  if (d_->mode == Mode::Full) {
    f.Flags = alphaFlags(fmt, premultiplied);
    f.Codec = OMTCodec_BGRA;
    f.Stride = fmt.width * 4;
    f.Data = const_cast<uint8_t*>(bgra.data());
    f.DataLength = static_cast<int>(bgra.size());
    d_->sendFull(f);
    return;
  }

  d_->openEncoder(fmt, true);
  const auto t0 = Clock::now();
  d_->packer.pack(fmt, bgra, premultiplied, d_->picture, d_->vmxAlpha ? &d_->alphaPlane : nullptr);
  d_->sendPicture(fmt, timestamp, t0, f);
}

void Sender::sendVideoNv12(const VideoFormat& fmt, const uint8_t* y, int yStride, const uint8_t* uv, int uvStride,
                           bool fullRange, int64_t timestamp) {
  if (fmt.alpha) throw std::invalid_argument("sendVideoNv12 is for a picture without alpha");
  if (!y || !uv || yStride < fmt.width || uvStride < fmt.width || fmt.width < 2 || fmt.height < 2 || fmt.width % 2 ||
      fmt.height % 2)
    throw std::invalid_argument("NV12 needs an even size and a stride of at least the width for each plane");
  if (d_->mode == Mode::Full && fullRange) throw std::invalid_argument("plain OMT takes limited-range NV12 only");
  if (d_->skipVideo()) return;
  OMTMediaFrame f = videoHeader(fmt, timestamp);

  if (d_->mode == Mode::Full) {
    // VMX takes limited-range NV12 as it is and makes its 4:2:2 itself. libomt reads the chroma plane right after
    // the luma plane, so planes that are apart, or a full-range picture, are copied first.
    const size_t plane = static_cast<size_t>(yStride) * fmt.height;
    f.Codec = OMTCodec_NV12;
    f.Stride = yStride;
    f.Data = const_cast<uint8_t*>(y);
    if (uv != y + plane || uvStride != yStride) {
      const size_t row = static_cast<size_t>(fmt.width);
      d_->uyva.resize(row * fmt.height * 3 / 2);
      for (int r = 0; r < fmt.height; ++r) std::memcpy(d_->uyva.data() + r * row, y + static_cast<size_t>(r) * yStride, row);
      for (int r = 0; r < fmt.height / 2; ++r)
        std::memcpy(d_->uyva.data() + row * fmt.height + r * row, uv + static_cast<size_t>(r) * uvStride, row);
      f.Stride = static_cast<int>(row);
      f.Data = d_->uyva.data();
    }
    f.DataLength = f.Stride * fmt.height * 3 / 2;
    d_->sendFull(f);
    return;
  }
  d_->openEncoder(fmt, true);
  const auto t0 = Clock::now();
  copyNv12(fmt, y, yStride, uv, uvStride, fullRange, d_->picture);
  d_->sendPicture(fmt, timestamp, t0, f);
}

void Sender::sendVideoUyvy(const VideoFormat& fmt, const uint8_t* uyvy, int stride, const uint8_t* alpha,
                           int alphaStride, bool premultiplied, int64_t timestamp) {
  if (fmt.width < 2 || fmt.height < 2 || fmt.width % 2 || !uyvy || stride < fmt.width * 2 ||
      (fmt.alpha && (!alpha || alphaStride < fmt.width)))
    throw std::invalid_argument("uyvy needs an even width and a stride of at least width * 2, and alpha a plane");
  if (d_->skipVideo()) return;
  if (d_->mode == Mode::Full) {
    d_->sendFullUyvy(fmt, uyvy, stride, alpha, alphaStride, premultiplied, timestamp);
    return;
  }
  OMTMediaFrame f = videoHeader(fmt, timestamp);
  const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - d_->start).count();

  // No alpha on an HX sender: the GPU makes the NV12 picture from the UYVY rows, and the encoder codes it there.
  if (!fmt.alpha && !d_->uyvyRefused.closed(nowMs) && d_->uyvyGpu) {
    if (!d_->uyvyToNv12) d_->uyvyToNv12 = std::make_unique<UyvyToNv12>();
    VideoFrame frame;
    frame.format = fmt;
    frame.timestamp = timestamp;
    frame.premultiplied = premultiplied;
    auto pic = std::make_shared<GpuPicture>();
    const auto t0 = Clock::now();  // the conversion counts in the encode time and the round trip
    try {
      d_->uyvyToNv12->convert(uyvy, stride, fmt.width, fmt.height, *pic);
    } catch (const std::runtime_error& e) {
      d_->uyvyRefused.fail(nowMs);  // no device, or no YUY2 input: packUyvy, and retried after a delay
      d_->uyvyToNv12.reset();
      d_->fellBack("uyvy on the gpu", e.what());
    }
    if (!d_->uyvyRefused.closed(nowMs)) {
      frame.gpu = std::move(pic);
      d_->sendGpu(frame, t0);  // already gated above
      if (d_->gpuRefused.closed(nowMs)) d_->uyvyRefused.fail(nowMs);  // the encoder took no D3D11 pictures
      else d_->uyvyRefused.succeed();
      return;
    }
  }

  d_->openEncoder(fmt, true);
  const auto t0 = Clock::now();
  packUyvy(fmt, uyvy, stride, alpha, alphaStride, premultiplied, d_->picture, d_->vmxAlpha ? &d_->alphaPlane : nullptr);
  d_->sendPicture(fmt, timestamp, t0, f);
}

void Sender::sendVideoD3D11(const VideoFormat& fmt, void* texture, int64_t timestamp) {
  if (fmt.alpha || !texture || fmt.width < 2 || fmt.height < 2 || fmt.width % 2 || fmt.height % 2)
    throw std::invalid_argument("a D3D11 picture needs a texture, an even size and no alpha");
  if (d_->skipVideo()) return;
  if (!d_->bgraToNv12) d_->bgraToNv12 = std::make_unique<BgraToNv12>();
  VideoFrame frame;
  frame.format = fmt;
  frame.timestamp = timestamp;
  auto pic = std::make_shared<GpuPicture>();
  const auto t0 = Clock::now();  // the conversion counts in the encode time and the round trip
  d_->bgraToNv12->convert(texture, fmt.width, fmt.height, *pic);
  frame.gpu = std::move(pic);
  if (d_->mode == Mode::Hx) d_->sendGpu(frame, t0);  // already gated above
  else d_->sendFullGpu(frame);
}

void Sender::sendVideo(const VideoFrame& frame) {
  const VideoFormat& fmt = frame.format;
  const size_t w = static_cast<size_t>(fmt.width), h = static_cast<size_t>(fmt.height);
  if (frame.gpu) {
    const AVFrame* pic = frame.gpu->frame;
    const std::vector<uint8_t>* alpha = fmt.alpha ? frame.gpu->alpha.get() : nullptr;
    const bool vmx = alpha != nullptr;  // otherwise alpha, if any, is stacked under the fill
    if (pic->width != fmt.width || pic->height != (vmx ? fmt.height : codedHeight(fmt)) ||
        (vmx && alpha->size() != static_cast<size_t>(fmt.width) * fmt.height))
      throw std::invalid_argument("the Gpu picture does not match its format");
    if (d_->skipVideo()) return;
    if (d_->mode == Mode::Hx) d_->sendGpu(frame, Clock::now());
    else d_->sendFullGpu(frame);
    return;
  }
  if (frame.nv12Y && frame.nv12UV) {
    if (d_->mode == Mode::Full && frame.fullRange) {  // VMX only takes limited-range NV12
      if (d_->skipVideo()) return;
      copyNv12(fmt, frame.nv12Y, fmt.width, frame.nv12UV, fmt.width, true, d_->picture);
      unpackUyvy(fmt, d_->picture, d_->uyva, nullptr);
      d_->sendFullUyvy(fmt, d_->uyva.data(), fmt.width * 2, nullptr, 0, false, frame.timestamp);
    } else {
      sendVideoNv12(fmt, frame.nv12Y, fmt.width, frame.nv12UV, fmt.width, frame.fullRange, frame.timestamp);
    }
    return;
  }
  if (!frame.uyvy.empty()) {
    if (frame.uyvy.size() < w * h * (fmt.alpha ? 3 : 2)) throw std::invalid_argument("uyvy is smaller than its format");
    const uint8_t* p = frame.uyvy.data();
    sendVideoUyvy(fmt, p, fmt.width * 2, fmt.alpha ? p + w * 2 * h : nullptr, fmt.width, frame.premultiplied,
                  frame.timestamp);
    return;
  }
  sendVideo(fmt, frame.bgra, frame.premultiplied, frame.timestamp);
}

void Sender::sendCoded(const CodedFrame& c) {
  if (c.data.empty() || c.format.width <= 0 || c.format.height <= 0)
    throw std::invalid_argument("a coded frame needs its data and its size");
  if (c.mode == Mode::Hx && (c.alphaBytes >= c.data.size() || (c.alphaBytes && c.alphaRepeats)))
    throw std::invalid_argument("alphaBytes must leave room for the fill, and a frame that repeats alpha has none");
  if (d_->skipVideo()) return;
  // Coded after pictures: the receiver's decoder has been on this sender's own stream, so the source stream has
  // to restart with a keyframe. Asked of the source at once; a fresh relay's first coded frame asks too.
  if (!d_->lastFrameCoded) {
    d_->previewEncoder.reset();
    d_->previewStamps.clear();
    d_->setPreviewRunning(false);  // coded frames have no separate preview
    d_->forward = true;
  }
  d_->lastFrameCoded = true;
  OMTMediaFrame f = videoHeader(c.format, c.timestamp);
  f.Flags = static_cast<OMTVideoFlags>(c.flags);
  f.ColorSpace = static_cast<OMTColorSpace>(c.colorSpace);
  f.Codec = c.mode == Mode::Hx ? static_cast<OMTCodec>(codecTag(c.codec)) : OMTCodec_VMX1;
  f.Data = const_cast<uint8_t*>(c.data.data());
  f.DataLength = static_cast<int>(c.data.size());
  if (c.mode == Mode::Hx) {  // the source's own number, so a frame lost before this sender shows downstream too
    d_->seqMeta = seqMetadata(c.seq, AlphaPart{c.alphaBytes, c.alphaRepeats}, false, c.encoder);
    f.FrameMetadata = d_->seqMeta.data();
    f.FrameMetadataLength = static_cast<int>(d_->seqMeta.size() + 1);
  }
  // A keyframe request, or a frame libomt dropped for a slow receiver, is for this source's source to answer.
  const uint64_t before = d_->congestion.totalDropped();
  d_->readCongestion(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - d_->start).count());
  if (d_->askedForKeyframe().any() || d_->congestion.totalDropped() > before) d_->forward = true;
  d_->noteSent(f.Timestamp);
  omt_send(d_->tx, &f);
  std::lock_guard lock(d_->statsMutex);
  d_->stats.encoder = "none";
  ++d_->stats.framesSent;
  d_->stats.keyframes += c.mode == Mode::Hx && c.keyframe ? 1 : 0;
}

bool Sender::keyframeRequested() { return d_->forward.exchange(false); }

bool Sender::hasReceivers() { return d_->hasReceivers(); }

void Sender::sendAudio(std::span<const float> planar, int sampleRate, int channels, int64_t timestamp) {
  if (channels <= 0 || channels > 32 || planar.empty() || planar.size() % static_cast<size_t>(channels) != 0)
    throw std::invalid_argument("audio must hold the same number of samples for each of 1 to 32 channels");
  if (omt_send_connections(d_->tx) == 0) return;  // an audio receiver need not take video
  OMTMediaFrame f = {};
  f.Type = OMTFrameType_Audio;
  f.Codec = OMTCodec_FPA1;
  f.Timestamp = timestamp;
  f.SampleRate = sampleRate;
  f.Channels = channels;
  f.SamplesPerChannel = static_cast<int>(planar.size() / static_cast<size_t>(channels));
  f.Data = const_cast<float*>(planar.data());
  f.DataLength = static_cast<int>(planar.size() * sizeof(float));
  omt_send(d_->tx, &f);
}

void Sender::requestKeyframe() { d_->appKeyframe = true; }

Tally Sender::tally() {
  OMTTally t = {};
  omt_send_gettally(d_->tx, 0, &t);
  return Tally{t.preview != 0, t.program != 0};
}

SenderStats Sender::stats() {
  OMTStatistics omt = {};
  omt_send_getvideostatistics(d_->tx, &omt);
  std::lock_guard lock(d_->statsMutex);
  SenderStats s = d_->stats;
  s.bytesSent = static_cast<uint64_t>(omt.BytesSent);
  s.connections = omt_send_connections(d_->tx);
  return s;
}

std::string Sender::address() const {
  char buf[OMT_MAX_STRING_LENGTH] = {};
  omt_send_getaddress(d_->tx, buf, sizeof(buf));
  return buf;
}

// ---------------------------------------------------------------- Receiver

// One Hx stream's decoder and its VMX alpha. The rules live here so a Receiver and a FrameDecoder decode a
// stream the same way; both feed it only the frames of one stream.
struct HxStream {
  std::unique_ptr<Decoder> decoder;
  AlphaDecoder alphaDecoder;  // VMX alpha
  std::shared_ptr<std::vector<uint8_t>> alpha;  // the last VMX alpha plane, which a frame may repeat
  // The alpha of each frame the decoder still holds, by timestamp: a software decoder hands pictures back late.
  std::deque<std::pair<int64_t, std::shared_ptr<const std::vector<uint8_t>>>> pendingAlpha;
  int alphaWidth = 0;
  int alphaHeight = 0;
  Codec codec = Codec::Hevc;
  bool haveCodec = false;
  bool haveAlpha = false;
  bool noGpu[2] = {};           // by codec: the GPU handed back a picture in memory, so that codec decodes in software
  bool pretendRefused = false;  // test hook, read as each GPU decoder opens

  // Makes the decoder when there is none: in software, with threads, for a codec the GPU refused.
  void open(Codec c) {
    if (decoder) return;
    const bool software = noGpu[static_cast<int>(c)];
    decoder = std::make_unique<Decoder>(c, software);
    // Test hook: stands in for a GPU without this codec's decoder, which no test PC has.
    pretendRefused = !software && envSet("OMTHX_TEST_GPU_DECODE_REFUSED");
  }

  // After a picture: true when the GPU decoder handed it back in memory, so FFmpeg decodes in software in the
  // GPU's context, on one thread. The stream restarts in a software decoder from the next keyframe; this picture
  // is dropped.
  // ponytail: latched per codec for this object's life, though a GPU may refuse only one profile or size. Upgrade
  // path: forget it when the stream's size changes.
  bool gpuRefused() {
    if (!decoder->refused() && !pretendRefused) return false;
    noGpu[static_cast<int>(decoder->codec())] = true;
    restart();
    return true;
  }

  // True when this frame is of the same stream as the last: same codec, same alpha layout. A change starts a
  // new stream, whose first picture must come from a keyframe.
  bool sameStream(Codec c, bool vmxAlpha) {
    const bool same = haveCodec && c == codec && vmxAlpha == haveAlpha;
    haveCodec = true;
    codec = c;
    haveAlpha = vmxAlpha;
    return same;
  }

  void forgetAlpha() {
    alpha.reset();
    pendingAlpha.clear();
  }

  // The stream restarts: the next picture comes from a keyframe.
  void restart() {
    decoder.reset();
    forgetAlpha();
  }

  // This frame's alpha plane: its VMX alpha decoded, or the last plane again. Null when there is none to be had.
  std::shared_ptr<const std::vector<uint8_t>> takeAlpha(const VideoFormat& fmt, AlphaPart part,
                                                        std::span<const uint8_t> vmx) {
    if (part.repeats) return alpha && alphaWidth == fmt.width && alphaHeight == fmt.height ? alpha : nullptr;
    if (!alpha || alpha.use_count() > 1) alpha = std::make_shared<std::vector<uint8_t>>();  // others hold the old one
    if (!alphaDecoder.decode(vmx, fmt.width, fmt.height, *alpha)) {
      alpha.reset();
    } else {
      alphaWidth = fmt.width;
      alphaHeight = fmt.height;
    }
    return alpha;
  }

  // Queues this frame's alpha for the picture the decoder hands back later with its timestamp.
  bool queueAlpha(const VideoFormat& fmt, AlphaPart part, std::span<const uint8_t> vmx, int64_t timestamp) {
    auto a = takeAlpha(fmt, part, vmx);
    if (!a) return false;
    pendingAlpha.emplace_back(timestamp, std::move(a));
    if (pendingAlpha.size() > 32) pendingAlpha.pop_front();  // far more than a decoder holds
    return true;
  }

  // The alpha of the picture at `timestamp`, dropping the older ones. Null when that frame had none.
  std::shared_ptr<const std::vector<uint8_t>> popAlpha(int64_t timestamp) {
    std::shared_ptr<const std::vector<uint8_t>> a;
    while (!pendingAlpha.empty() && !a) {
      if (pendingAlpha.front().first == timestamp) a = pendingAlpha.front().second;
      pendingAlpha.pop_front();
    }
    return a;
  }
};

struct Receiver::Impl {
  omt_receive_t* rx = nullptr;
  PixelFormat pixels = PixelFormat::Bgra;
  HxStream hx;  // Hx sources: the decoder and its VMX alpha
  Packer packer;
  Nv12 picture;
  Nv12 stretched;  // a limited-range picture stretched to the full range an app's NV12 output promises
  bool waiting = true;  // Hx: discard until a keyframe
  bool haveLast = false;
  int64_t lastTimestamp = 0;
  std::atomic<bool> currentPreview{false};  // the stream requested, even before its first frame arrives
  std::atomic<bool> joinSent{false};  // after the first keyframe every request is for loss
  bool lastPreview = false;  // the last frame came from a preview stream
  bool haveSeq = false;  // the source numbers its frames (this version on); older ones are judged by timestamp
  uint64_t lastSeq = 0;
  uint64_t count = 0;    // Hx frames seen, the number given to frames of a source that does not number them
  Clock::time_point lastAsk{};
  Clock::time_point lastEcho{};  // the last reply naming a delivered picture (Receiver::receiveVideo)
  std::atomic<bool> askPending{false};  // requestKeyframe, served on the receiving thread
  OMTMediaFrame* stash = nullptr;  // a video frame taken from libomt while looking ahead, used by the next call
  int skips = 0;                   // pictures skipped in this receiveVideo call, at most kMaxSkips
  bool lookedBehind = false;       // the last look ahead found a newer frame already waiting
  Readback readback;               // Hx pictures to memory without waiting on each copy (after decoder: goes first)
  RetryGate readbackFailed;        // the GPU refused a copy: the pictures come over as before, retried after a delay
  RetryGate gpuBgraFailed;         // the video processor refused BGRA: copy NV12 and convert on the CPU, retried later
  Clock::time_point start = Clock::now();  // the clock the retry gates count from
  std::mutex statsMutex;
  ReceiverStats stats;

  void fellBack(std::string_view path, const char* what) {
    std::lock_guard lock(statsMutex);
    stats.lastFallback = std::string(path) + ": " + what;
  }

  // Hands out the oldest ready picture in the pixels asked for, bounded by the caller's deadline.
  bool deliver(VideoFrame& out, bool wait, Clock::time_point deadline) {
    Readback::Picture p;
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    try {
      if (!readback.take(wait, deadline, picture, out.bgra, p)) return false;
      readbackFailed.succeed();
    } catch (const std::runtime_error& e) {
      readbackFailed.fail(nowMs);
      fellBack("gpu readback", e.what());
      return false;
    }
    // A picture that does not match its header is treated like a decode error, as on the path without Readback.
    auto mismatch = [&] {
      out.nv12Y = out.nv12UV = nullptr;
      waiting = true;
      discard();
      return false;
    };
    try {
      if (pixels == PixelFormat::Nv12) {
        checkNv12Picture(p.format, picture, nullptr);
        fullRangePlanes(p.format, picture, stretched, out.nv12Y, out.nv12UV);
      } else if (pixels == PixelFormat::Uyvy) {
        unpackUyvyFullRange(p.format, picture, stretched, out.uyvy, nullptr);
      } else if (!p.bgra) {
        packer.unpack(p.format, picture, out.bgra, nullptr);
      } else if (out.bgra.size() != static_cast<size_t>(p.format.width) * p.format.height * 4) {
        return mismatch();  // the GPU made the decoder's size, not the header's
      }
    } catch (const std::invalid_argument&) {
      return mismatch();
    }
    out.gpu.reset();
    out.format = p.format;
    out.premultiplied = false;
    out.timestamp = p.timestamp;
    std::lock_guard lock(statsMutex);
    stats.lastDecodeMs = msSince(p.started);  // from the decode, though the picture may go out a call late
    ++stats.framesReceived;
    return true;
  }

  // Asks the sender for a keyframe, at most once per 200 ms. Receiving thread only.
  void ask() {
    const auto now = Clock::now();
    if (now - lastAsk < std::chrono::milliseconds(200)) return;
    askPending = false;
    lastAsk = now;
    std::string request = keyframeRequest(currentPreview, !joinSent);
    OMTMediaFrame m = {};
    m.Type = OMTFrameType_Metadata;
    m.Data = request.data();
    m.DataLength = static_cast<int>(request.size() + 1);
    omt_receive_send(rx, &m);
    joinSent = true;
  }

  // Counts a discarded frame and asks for a keyframe.
  void discard() {
    {
      std::lock_guard lock(statsMutex);
      ++stats.framesDiscarded;
    }
    ask();
  }

  void restartStream() {
    joinSent = false;
    hx.restart();
    readback.clear();
    lookedBehind = false;
    waiting = true;
  }

  // Hx: true when this access unit can be used. A lost coded frame breaks the picture until the next keyframe;
  // a frame the app skipped does not, as the encoder never saw it. Only the frame number tells them apart.
  // vmx: the frame has VMX alpha. VMX frames stand alone, so only the fill decides what is a keyframe.
  bool admit(const OMTMediaFrame* f, Codec codec, std::span<const uint8_t> au, bool vmx, uint64_t& seqOut) {
    const bool same = hx.sameStream(codec, vmx);
    uint64_t seq = 0;
    const bool numbered = parseSeq(metadataOf(f), seq);
    const bool sequenceGap = numbered && haveSeq && seq != lastSeq + 1;
    // TCP preserves ordering within a source session. A backward jump (but not uint64 wrap)
    // means a new numbering epoch even when the codec and alpha layout are unchanged.
    // In particular, a frame-threaded decoder can still hold old pictures: pairing one with
    // the new alpha queue would discard the new mask and strand recovery at every keyframe.
    if (!same || (sequenceGap && seq < lastSeq)) restartStream();
    if (numbered) {
      if (sequenceGap) waiting = true;
      lastSeq = seq;
    } else if (haveLast && isGap(lastTimestamp, f->Timestamp, f->FrameRateN, f->FrameRateD)) {
      waiting = true;
    }
    haveSeq = numbered;
    lastTimestamp = f->Timestamp;
    haveLast = true;
    seqOut = numbered ? seq : count;
    ++count;
    if (waiting && !isKeyframe(codec, au)) {
      discard();
      return false;
    }
    if (waiting) joinSent = true;
    return true;
  }
};

Receiver::Receiver(const std::string& address, PixelFormat pixels, bool preview) : d_(std::make_unique<Impl>()) {
  d_->pixels = pixels;
  d_->currentPreview = pixels != PixelFormat::Coded && preview;
  // Nv12 packs a plain OMT source's UYVY, which is already YUV, rather than converting BGRA back.
  const bool uyvy = pixels == PixelFormat::Uyvy || pixels == PixelFormat::Gpu || pixels == PixelFormat::Nv12;
  d_->rx = omt_receive_create(
      address.c_str(), static_cast<OMTFrameType>(OMTFrameType_Video | OMTFrameType_Audio | OMTFrameType_Metadata),
      uyvy ? OMTPreferredVideoFormat_UYVYorUYVA : OMTPreferredVideoFormat_BGRA,
      pixels == PixelFormat::Coded ? OMTReceiveFlags_CompressedOnly
                                   : (preview ? OMTReceiveFlags_Preview : OMTReceiveFlags_None));
  if (!d_->rx) throw std::runtime_error("cannot connect to the OMT source \"" + address + "\"");
  if (pixels == PixelFormat::Coded) d_->stats.decoder = "none";
}

Receiver::~Receiver() { omt_receive_destroy(d_->rx); }

bool Receiver::receiveVideo(VideoFrame& out, int timeoutMs) {
  const auto deadline = timeoutMs < 0 ? Clock::time_point::max() : Clock::now() + std::chrono::milliseconds(timeoutMs);
  if (!receiveOne(out, timeoutMs, deadline)) return false;
  // About four times a second, name the picture just handed out, so the sender can time the round trip.
  const auto now = Clock::now();
  if (now - d_->lastEcho >= std::chrono::milliseconds(250)) {
    d_->lastEcho = now;
    const std::string echo = std::string(kEchoTag) + std::to_string(out.timestamp) + "\" />";
    OMTMediaFrame m = {};
    m.Type = OMTFrameType_Metadata;
    m.Data = const_cast<char*>(echo.c_str());
    m.DataLength = static_cast<int>(echo.size() + 1);  // with the terminating null, like the keyframe request
    omt_receive_send(d_->rx, &m);
  }
  return true;
}

bool Receiver::receiveOne(VideoFrame& out, int timeoutMs, Clock::time_point deadline) {
  if (d_->pixels == PixelFormat::Coded) return false;
  out.nv12Y = out.nv12UV = nullptr;  // set below only for an Nv12 receiver, and only for this call
  out.fullRange = true;              // only a Gpu picture can hold limited-range values
  const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - d_->start).count();
  if (d_->askPending) d_->ask();
  // A copy left over from the last call goes out as soon as it is done, unless the next frame comes first (then
  // the copies overlap, as a 4K stream needs on a GTX 1650). Waiting for the next frame instead kept a receiver
  // that once missed the half-frame wait a frame behind: 1080p60 at 25 ms against 15.
  // An infinite network wait must not also mean an infinite GPU poll.
  auto readbackDeadline = [&] {
    return timeoutMs < 0 ? Clock::now() + std::chrono::milliseconds(50) : deadline;
  };
  const auto pendingDeadline = readbackDeadline();
  while (!d_->stash && d_->readback.pending() && !d_->readbackFailed.closed(nowMs)) {
    // Probe once before looking for a successor, without blocking a newer packet behind an old copy.
    if (d_->deliver(out, false, Clock::now())) return true;
    if ((d_->stash = omt_receive(d_->rx, OMTFrameType_Video, 0))) break;
    if (Clock::now() >= pendingDeadline) return false;
    d_->readback.nap();
    if (Clock::now() >= pendingDeadline) return false;
  }
  // A stashed frame is still valid: libomt keeps a frame until the next omt_receive for video.
  int remaining = timeoutMs;
  if (timeoutMs >= 0) {
    const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
    remaining = left > 0 ? static_cast<int>(left) : 0;
  }
  OMTMediaFrame* f = d_->stash ? std::exchange(d_->stash, nullptr)
                              : omt_receive(d_->rx, OMTFrameType_Video, remaining);
  // No newer frame came: a ready copy can still be returned without waiting or discarding the slot.
  if (!f) return d_->readback.pending() && d_->deliver(out, true, readbackDeadline());
  VideoFormat fmt = formatOf(f);

  Codec codec = Codec::Hevc;
  if (!codecFromTag(static_cast<int>(f->Codec), codec)) {
    // Plain OMT: libomt already decoded VMX to the format asked for.
    const bool uyvy = d_->pixels != PixelFormat::Bgra;
    if (!f->Data || fmt.width <= 0 || fmt.height <= 0) return false;
    if (uyvy ? (f->Codec != OMTCodec_UYVY && f->Codec != OMTCodec_UYVA) : f->Codec != OMTCodec_BGRA) return false;
    if (uyvy) fmt.alpha = fmt.alpha && f->Codec == OMTCodec_UYVA;
    const size_t rowBytes = static_cast<size_t>(fmt.width) * (uyvy ? 2 : 4);
    const size_t plane = static_cast<size_t>(f->Stride) * fmt.height;
    const size_t needed =  // the bytes the copies below read
        uyvy && fmt.alpha ? plane + static_cast<size_t>(f->Stride / 2) * (fmt.height - 1) + rowBytes / 2 : plane;
    if (static_cast<size_t>(f->Stride) < rowBytes || f->DataLength < 0 || static_cast<size_t>(f->DataLength) < needed)
      return false;  // a header that does not match its data
    const auto* data = static_cast<const uint8_t*>(f->Data);
    if (d_->pixels == PixelFormat::Nv12) {  // the fill only, re-ranged to full-range NV12 like a decoded Hx picture
      fmt.alpha = false;
      try {
        packUyvy(fmt, data, f->Stride, nullptr, 0, false, d_->picture);
      } catch (const std::invalid_argument&) {
        return false;  // an odd size in the header: drop it like a decode error
      }
      out.nv12Y = d_->picture.y.data();
      out.nv12UV = d_->picture.uv.data();
      out.gpu.reset();
      out.format = fmt;
      out.premultiplied = false;
      out.timestamp = f->Timestamp;
      std::lock_guard lock(d_->statsMutex);
      d_->stats.mode = Mode::Full;
      d_->stats.decoder = "vmx";
      d_->stats.encoder = "vmx";
      ++d_->stats.framesReceived;
      return true;
    }
    std::vector<uint8_t>& dst = uyvy ? out.uyvy : out.bgra;
    dst.resize(rowBytes * fmt.height + (uyvy && fmt.alpha ? rowBytes / 2 * fmt.height : 0));
    for (int r = 0; r < fmt.height; ++r)
      std::memcpy(dst.data() + r * rowBytes, data + static_cast<size_t>(r) * f->Stride, rowBytes);
    if (uyvy && fmt.alpha) {  // libomt's UYVA: the alpha plane follows, rows Stride / 2 apart
      const size_t alphaRow = rowBytes / 2;
      for (int r = 0; r < fmt.height; ++r)
        std::memcpy(dst.data() + rowBytes * fmt.height + r * alphaRow,
                    data + plane + static_cast<size_t>(r) * (f->Stride / 2), alphaRow);
    }
    // Without alpha libomt decodes BGRX, and libvmx fills its alpha with 255 (VMX_DecodeBGRX), so BGRA is opaque.
    out.gpu.reset();
    out.format = fmt;
    out.premultiplied = fmt.alpha && (f->Flags & OMTVideoFlags_PreMultiplied) != 0;
    out.timestamp = f->Timestamp;
    std::lock_guard lock(d_->statsMutex);
    d_->stats.mode = Mode::Full;
    d_->stats.decoder = "vmx";
    d_->stats.encoder = "vmx";
    ++d_->stats.framesReceived;
    return true;
  }

  // OMT-HX: the patched libomt hands the HEVC or H.264 access unit over untouched.
  if (!f->CompressedData || f->CompressedLength <= 0) return false;
  // The sender's encoder, for the receiver's stats panel. Older sources do not send it.
  const std::string encoder(parseEncoder(metadataOf(f)));  // a copy: f's metadata goes when we look ahead
  // A preview stream's frame carries the source's size and flags, but holds a smaller fill without alpha.
  const bool small = isPreviewStream(metadataOf(f));
  if (small) fmt.alpha = false;
  if (small != d_->lastPreview) {  // the source started or stopped its preview stream: a new stream, a new size
    d_->restartStream();
    d_->lastPreview = small;
  }
  const std::span<const uint8_t> data(static_cast<const uint8_t*>(f->CompressedData),
                                      static_cast<size_t>(f->CompressedLength));
  std::span<const uint8_t> au, vmx;
  AlphaPart part;
  if (!splitFrame(f, data, au, vmx, part)) {
    d_->waiting = true;
    d_->discard();
    return false;
  }
  const bool vmxAlpha = fmt.alpha && part.any();  // otherwise alpha, if any, is stacked under the fill
  uint64_t seq = 0;
  if (!d_->admit(f, codec, au, vmxAlpha, seq)) return false;
  if (d_->waiting) d_->hx.forgetAlpha();  // a recovery keyframe carries its own alpha
  d_->hx.open(codec);
  auto fail = [&] {
    d_->waiting = true;
    d_->hx.forgetAlpha();
    d_->discard();
    return false;
  };

  const auto t0 = Clock::now();
  if (vmxAlpha && !d_->hx.queueAlpha(fmt, part, vmx, f->Timestamp)) return fail();
  int64_t timestamp = 0;
  const bool gpu = d_->pixels == PixelFormat::Gpu;
  const auto decoded = std::make_shared<GpuPicture>();
  const Decoded result = d_->hx.decoder->decodeFrame(au, f->Timestamp, decoded->frame, timestamp);
  if (result == Decoded::NeedMore) {  // the decoder took the keyframe and is filling its pipeline
    d_->waiting = false;
    return false;
  }
  if (result != Decoded::Picture || d_->hx.gpuRefused()) return fail();  // fail asks for the keyframe
  if (!gpu) {
    // Bringing a 4K picture to memory costs far more than decoding it (about 30 ms against 1 ms on a GTX 1650).
    // If the next frame is already queued, this picture is stale: it stays decoded, as the next one refers to it,
    // but is not brought over. A receiver slower than the stream then shows the newest picture, and libomt's
    // queue never overflows and drops a coded frame, which would break the picture until a keyframe.
    constexpr int kMaxSkips = 8;  // a decoder slower than the stream still delivers every ninth picture
    // Behind means a newer frame was waiting on the last look too: two frames that arrive together (a network
    // burst) are both shown, and only a receiver that stays behind skips.
    if (OMTMediaFrame* next = omt_receive(d_->rx, OMTFrameType_Video, 0)) {
      d_->stash = next;  // taken by the call below, or by the app's next call
      const bool behind = std::exchange(d_->lookedBehind, true);
      // Zero-timeout callers can drain queued packets without sleeping; keep the existing skip bound.
      if (behind && d_->skips < kMaxSkips && (timeoutMs == 0 || Clock::now() < deadline)) {
        d_->waiting = false;
        struct Depth {
          int& n;
          ~Depth() { --n; }
        } depth{++d_->skips};
        return receiveOne(out, timeoutMs, deadline);
      }
    } else {
      d_->lookedBehind = false;
    }
    // In video memory and without alpha: queue this picture's copy (converted to BGRA on the GPU for a Bgra
    // receiver) and hand it out if it is done within half a frame, else on the next call. Waiting for every copy
    // instead held a GTX 1650 to 46 fps at 4K NV12 and 21 at BGRA (2026-11-04).
    if (!fmt.alpha && !d_->readbackFailed.closed(nowMs) && Readback::accepts(decoded->frame)) {
      if (small) {
        fmt.width = decoded->frame->width;
        fmt.height = decoded->frame->height;
      }
      bool queued = false;
      const bool bgra = d_->pixels == PixelFormat::Bgra && !d_->gpuBgraFailed.closed(nowMs);
      try {
        d_->readback.push(decoded->frame, fmt, timestamp, bgra, t0);
        queued = true;
        if (bgra) d_->gpuBgraFailed.succeed();
      } catch (const std::runtime_error& e) {
        if (bgra) d_->gpuBgraFailed.fail(nowMs);
        else d_->readbackFailed.fail(nowMs);
        d_->fellBack(bgra ? "bgra on the gpu" : "gpu readback", e.what());
      }
      if (!queued && bgra && !d_->readbackFailed.closed(nowMs)) {
        try {
          d_->readback.push(decoded->frame, fmt, timestamp, false, t0);
          queued = true;
        } catch (const std::runtime_error& e) {
          d_->readbackFailed.fail(nowMs);
          d_->fellBack("gpu readback", e.what());
        }
      }
      if (queued) {
        d_->waiting = false;
        {
          std::lock_guard lock(d_->statsMutex);
          d_->stats.mode = Mode::Hx;
          d_->stats.codec = codec;
          d_->stats.decoder = d_->hx.decoder->name();
          if (!encoder.empty()) d_->stats.encoder = encoder;
        }
        return d_->deliver(out, false, readbackDeadline());
      }
    }
    if (!downloadNv12(decoded->frame, d_->picture)) return fail();
  }
  std::shared_ptr<GpuPicture> picture = gpu ? decoded : nullptr;
  std::shared_ptr<const std::vector<uint8_t>> alpha;  // the alpha of the frame the picture came from
  if (vmxAlpha) {
    alpha = d_->hx.popAlpha(timestamp);
    if (!alpha) return fail();
  }
  if (small) {
    fmt.width = gpu ? picture->frame->width : d_->picture.width;
    fmt.height = gpu ? picture->frame->height : d_->picture.height;
  }
  bool ok = true;
  if (gpu) {
    ok = picture->frame->width == fmt.width && picture->frame->height == (vmxAlpha ? fmt.height : codedHeight(fmt));
    picture->alpha = alpha;
  } else {
    try {
      if (d_->pixels == PixelFormat::Nv12) {
        // The decoder's own planes, or a stretched copy; either stays valid until the next receiveVideo call.
        checkNv12Picture(fmt, d_->picture, alpha ? alpha->data() : nullptr);
        fullRangePlanes(fmt, d_->picture, d_->stretched, out.nv12Y, out.nv12UV);
      } else if (d_->pixels == PixelFormat::Uyvy) {
        unpackUyvyFullRange(fmt, d_->picture, d_->stretched, out.uyvy, alpha ? alpha->data() : nullptr);
      } else {
        d_->packer.unpack(fmt, d_->picture, out.bgra, alpha ? alpha->data() : nullptr);
      }
    } catch (const std::invalid_argument&) {
      ok = false;  // the picture does not match its header: treat it like a decode error
    }
  }
  if (!ok) return fail();
  d_->waiting = false;
  out.fullRange = gpu ? isFullRange(picture->frame) : true;
  out.gpu = std::move(picture);
  out.format = fmt;
  if (d_->pixels == PixelFormat::Nv12) out.format.alpha = false;
  out.premultiplied = out.format.alpha;
  out.timestamp = timestamp;
  std::lock_guard lock(d_->statsMutex);
  d_->stats.mode = Mode::Hx;
  d_->stats.codec = codec;
  d_->stats.decoder = d_->hx.decoder->name() + (vmxAlpha ? " + vmx alpha" : "");
  if (!encoder.empty()) d_->stats.encoder.assign(encoder.begin(), encoder.end());
  d_->stats.lastDecodeMs = msSince(t0);
  ++d_->stats.framesReceived;
  return true;
}

bool Receiver::receiveCoded(CodedFrame& out, int timeoutMs) {
  if (d_->pixels != PixelFormat::Coded) return false;
  if (d_->askPending) d_->ask();
  const OMTMediaFrame* f = omt_receive(d_->rx, OMTFrameType_Video, timeoutMs);
  if (!f || !f->CompressedData || f->CompressedLength <= 0 || f->Width <= 0 || f->Height <= 0) return false;
  const std::span<const uint8_t> data(static_cast<const uint8_t*>(f->CompressedData),
                                      static_cast<size_t>(f->CompressedLength));
  Codec codec = Codec::Hevc;
  if (codecFromTag(static_cast<int>(f->Codec), codec)) {
    std::span<const uint8_t> fill, vmx;
    AlphaPart part;
    if (!splitFrame(f, data, fill, vmx, part)) return false;
    uint64_t seq = 0;
    if (!d_->admit(f, codec, fill, part.any(), seq)) return false;
    d_->waiting = false;
    out.mode = Mode::Hx;
    out.codec = codec;
    out.keyframe = isKeyframe(codec, fill);
    out.seq = seq;
    out.alphaBytes = part.bytes;
    out.alphaRepeats = part.repeats;
    out.encoder = parseEncoder(metadataOf(f));
  } else if (f->Codec == OMTCodec_VMX1) {
    out.mode = Mode::Full;
    out.keyframe = true;
    out.seq = 0;
    out.alphaBytes = 0;
    out.alphaRepeats = false;
    out.encoder.clear();
  } else {
    return false;
  }
  out.format = formatOf(f);
  out.timestamp = f->Timestamp;
  out.flags = static_cast<int>(f->Flags);
  out.colorSpace = static_cast<int>(f->ColorSpace);
  out.data.assign(data.begin(), data.end());
  std::lock_guard lock(d_->statsMutex);
  d_->stats.mode = out.mode;
  d_->stats.codec = codec;
  ++d_->stats.framesReceived;
  return true;
}

void Receiver::requestKeyframe() { d_->askPending = true; }

bool Receiver::receiveAudio(AudioFrame& out, int timeoutMs) {
  OMTMediaFrame* f = omt_receive(d_->rx, OMTFrameType_Audio, timeoutMs);
  if (!f || !f->Data || f->Channels <= 0 || f->SamplesPerChannel <= 0) return false;
  out.sampleRate = f->SampleRate;
  out.channels = f->Channels;
  out.samples = f->SamplesPerChannel;
  out.timestamp = f->Timestamp;
  const float* p = static_cast<const float*>(f->Data);
  out.planar.assign(p, p + static_cast<size_t>(f->Channels) * f->SamplesPerChannel);
  return true;
}

void Receiver::setPreview(bool preview) {
  if (d_->pixels == PixelFormat::Coded) return;
  omt_receive_setflags(d_->rx, preview ? OMTReceiveFlags_Preview : OMTReceiveFlags_None);
  d_->currentPreview = preview;
  d_->joinSent = false;
  d_->askPending = true;  // the other stream's first frame may not be a keyframe
}

void Receiver::setTally(Tally tally) {
  OMTTally t = {tally.preview ? 1 : 0, tally.program ? 1 : 0};
  omt_receive_settally(d_->rx, &t);
}

ReceiverStats Receiver::stats() {
  OMTStatistics omt = {};
  omt_receive_getvideostatistics(d_->rx, &omt);
  std::lock_guard lock(d_->statsMutex);
  ReceiverStats s = d_->stats;
  s.bytesReceived = static_cast<uint64_t>(omt.BytesReceived);
  return s;
}

bool probe(const std::string& address, int timeoutMs, SourceInfo& out) {
  // Preview: a plain OMT sender sends only the preview part of each VMX frame, and the header keeps the full
  // size. CompressedOnly: libomt does not decode, so it does not rewrite the header to the preview's size.
  omt_receive_t* rx = omt_receive_create(
      address.c_str(), OMTFrameType_Video, OMTPreferredVideoFormat_BGRA,
      static_cast<OMTReceiveFlags>(OMTReceiveFlags_Preview | OMTReceiveFlags_CompressedOnly));
  if (!rx) return false;
  const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
  bool found = false;
  for (;;) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    if (left <= 0) break;
    const OMTMediaFrame* f = omt_receive(rx, OMTFrameType_Video, static_cast<int>(left));
    if (!f || f->Width <= 0 || f->Height <= 0) continue;
    Codec codec = Codec::Hevc;
    out.mode = codecFromTag(static_cast<int>(f->Codec), codec) ? Mode::Hx : Mode::Full;
    out.codec = codec;
    out.format = formatOf(f);
    found = true;
    break;
  }
  omt_receive_destroy(rx);
  return found;
}

std::vector<std::string> discover() {
  int count = 0;
  char** names = omt_discovery_getaddresses(&count);
  std::vector<std::string> out;
  for (int i = 0; names && i < count; ++i) out.emplace_back(names[i]);
  return out;
}

// ---------------------------------------------------------------- FrameDecoder

struct FrameDecoder::Impl {
  explicit Impl(PixelFormat p) : pixels(p) {
    if (p != PixelFormat::Uyvy && p != PixelFormat::Nv12)
      throw std::invalid_argument("FrameDecoder decodes Uyvy and Nv12 only");
  }
  ~Impl() { VMX_Destroy(vmx); }

  PixelFormat pixels;
  HxStream hx;
  Nv12 picture;
  Nv12 stretched;  // a limited-range picture stretched to the full range an app's NV12 output promises
  bool waiting = true;  // Hx: no picture until a keyframe
  ::VMX_INSTANCE* vmx = nullptr;
  int width = 0;
  int height = 0;
};

FrameDecoder::FrameDecoder(PixelFormat pixels) : d_(std::make_unique<Impl>(pixels)) {}

FrameDecoder::~FrameDecoder() = default;

void FrameDecoder::reset() {
  d_->hx.restart();
  d_->waiting = true;
}

std::string FrameDecoder::name() const {
  if (d_->vmx) return "vmx";
  return d_->hx.decoder ? d_->hx.decoder->name() : std::string();
}

bool FrameDecoder::decode(const CodedFrame& c, VideoFrame& out) {
  const VideoFormat& fmt = c.format;
  if (c.data.empty() || fmt.width <= 0 || fmt.height <= 0 || c.data.size() > 0x7FFFFFFF) return false;
  out.gpu.reset();
  out.nv12Y = out.nv12UV = nullptr;
  out.fullRange = true;
  // VMX is intra only: every frame stands alone, so there is no keyframe to wait for.
  if (c.mode == Mode::Full) {
    if (!d_->vmx || fmt.width != d_->width || fmt.height != d_->height) {
      VMX_Destroy(d_->vmx);
      d_->vmx = VMX_Create(VMX_SIZE{fmt.width, fmt.height}, VMX_PROFILE_OMT_SQ, VMX_COLORSPACE_BT709);
      d_->width = d_->vmx ? fmt.width : 0;
      d_->height = d_->vmx ? fmt.height : 0;
      if (!d_->vmx) return false;
    }
    if (VMX_LoadFrom(d_->vmx, const_cast<uint8_t*>(c.data.data()), static_cast<int>(c.data.size())) != VMX_ERR_OK)
      return false;
    if (d_->pixels == PixelFormat::Nv12) {
      // The fill only, packed to full-range NV12 as a Receiver of a plain OMT source does. No alpha.
      VideoFormat fill = fmt;
      fill.alpha = false;
      std::vector<uint8_t> uyvy(static_cast<size_t>(fill.width) * fill.height * 2);
      if (VMX_DecodeUYVY(d_->vmx, uyvy.data(), fill.width * 2) != VMX_ERR_OK) return false;
      try {
        packUyvy(fill, uyvy.data(), fill.width * 2, nullptr, 0, false, d_->picture);
      } catch (const std::invalid_argument&) {
        return false;
      }
      out.nv12Y = d_->picture.y.data();
      out.nv12UV = d_->picture.uv.data();
      out.format = fill;
      out.premultiplied = false;
      out.timestamp = c.timestamp;
      return true;
    }
    out.uyvy.resize(static_cast<size_t>(fmt.width) * fmt.height * (fmt.alpha ? 3 : 2));
    const int stride = fmt.width * 2;
    const VMX_ERR err = fmt.alpha ? VMX_DecodeUYVA(d_->vmx, out.uyvy.data(), stride)
                                  : VMX_DecodeUYVY(d_->vmx, out.uyvy.data(), stride);
    if (err != VMX_ERR_OK) {
      out.uyvy.clear();
      return false;
    }
    out.format = fmt;
    out.premultiplied = fmt.alpha && (c.flags & OMTVideoFlags_PreMultiplied) != 0;
    out.timestamp = c.timestamp;
    return true;
  }

  // Hx: the same decode and alpha handling as Receiver::receiveVideo.
  if (c.alphaBytes >= c.data.size()) {  // no room for the fill: the stream is broken
    d_->waiting = true;
    d_->hx.forgetAlpha();
    return false;
  }
  const std::span<const uint8_t> data(c.data);
  const std::span<const uint8_t> fill = data.first(data.size() - c.alphaBytes);
  const std::span<const uint8_t> vmx = data.subspan(data.size() - c.alphaBytes);
  const AlphaPart part{c.alphaBytes, c.alphaRepeats};
  const bool vmxAlpha = fmt.alpha && part.any();  // otherwise alpha, if any, is stacked under the fill
  if (!d_->hx.sameStream(c.codec, vmxAlpha)) {
    d_->hx.restart();
    d_->waiting = true;
  }
  auto fail = [&] {
    d_->waiting = true;
    d_->hx.forgetAlpha();
    return false;
  };
  if (d_->waiting) {
    if (!c.keyframe) return false;
    d_->hx.forgetAlpha();  // a recovery keyframe carries its own alpha
  }
  d_->hx.open(c.codec);
  if (vmxAlpha && !d_->hx.queueAlpha(fmt, part, vmx, c.timestamp)) return fail();
  int64_t timestamp = 0;
  const Decoded result = d_->hx.decoder->decode(fill, c.timestamp, d_->picture, timestamp);
  if (result == Decoded::NeedMore) {  // the decoder took the keyframe and is filling its pipeline
    d_->waiting = false;
    return false;
  }
  if (result != Decoded::Picture || d_->hx.gpuRefused()) return fail();  // no source to ask: waits for a keyframe
  std::shared_ptr<const std::vector<uint8_t>> alpha;
  if (vmxAlpha) {
    alpha = d_->hx.popAlpha(timestamp);
    if (!alpha) return fail();
  }
  if (d_->pixels == PixelFormat::Nv12) {
    // The decoder's own planes, or a stretched copy, valid until the next decode. Alpha, if any, is dropped.
    try {
      checkNv12Picture(fmt, d_->picture, alpha ? alpha->data() : nullptr);
    } catch (const std::invalid_argument&) {
      return fail();
    }
    fullRangePlanes(fmt, d_->picture, d_->stretched, out.nv12Y, out.nv12UV);
  } else {
    try {
      unpackUyvyFullRange(fmt, d_->picture, d_->stretched, out.uyvy, alpha ? alpha->data() : nullptr);
    } catch (const std::invalid_argument&) {
      return fail();  // the picture does not match its header: treat it like a decode error
    }
  }
  d_->waiting = false;
  out.format = fmt;
  out.premultiplied = fmt.alpha;
  out.timestamp = timestamp;
  return true;
}

}  // namespace omthx
