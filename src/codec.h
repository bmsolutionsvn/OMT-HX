#pragma once
// Internal to omthx. Apps include omthx/omthx.h only.
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "omthx/omthx.h"

struct AVBufferRef;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwsContext;
struct VMX_INSTANCE;

namespace omthx {

inline constexpr int kCodecHevc = 0x43564548;  // 'HEVC' as OMT writes FourCCs
inline constexpr int kCodecH264 = 0x34363248;  // 'H264'
// A receiver's reply naming a frame it handed to its app, by timestamp: <OMTHX Echo="123456" />. The sender times
// the round trip on its own clock (SenderStats::roundTripMs).
inline constexpr char kEchoTag[] = "<OMTHX Echo=\"";

// ---- pure functions (src/pure.cpp) ----
uint8_t mulDiv255(unsigned value, unsigned alpha);  // value * alpha / 255, rounded; both 0 to 255
int codecTag(Codec codec);                 // the tag an Hx frame of this codec carries
bool codecFromTag(int tag, Codec& out);    // false for a tag that is not an Hx codec
const char* codecName(Codec codec);        // "hevc" or "h264"
int64_t targetBitrate(const VideoFormat& format, Quality quality, Codec codec);  // one stream, alpha stacked
// With VMX alpha the GPU codes the fill alone, at the bitrate of the same source without alpha.
int64_t fillBitrate(const VideoFormat& format, Quality quality, Codec codec);
bool hasNalType(Codec codec, std::span<const uint8_t> annexB, int type);
bool isKeyframe(Codec codec, std::span<const uint8_t> annexB);
// Alpha travels one of two ways. Stacked (sources before 2026-10-21): one picture, the alpha picture under the fill.
// VMX: the GPU codes the fill alone, at the display size, and the CPU codes the alpha plane as one grey VMX plane;
// each OMT frame carries the fill's access unit, then the VMX alpha, and its metadata says how long the VMX alpha is,
// or that the frame repeats the previous frame's alpha and carries none.
int alphaTop(int height);                       // stacked: row where the alpha picture starts
int codedHeight(const VideoFormat& format);     // stacked: height of the picture the encoder sees
bool vmxAlphaFits(const VideoFormat& format);   // VMX takes 16x16 to 7680x4320; smaller or larger alpha is stacked
bool isGap(int64_t previous, int64_t current, int fpsN, int fpsD);
// Per-frame metadata that numbers each coded frame, so a receiver can tell a frame lost on the way
// (the number jumps) from a frame the app never sent (only the timestamp jumps).
// What an HX frame's metadata says about VMX alpha.
struct AlphaPart {
  size_t bytes = 0;      // the frame ends with this many bytes of VMX alpha
  bool repeats = false;  // the frame carries no alpha: the previous frame's alpha holds
  bool any() const { return bytes > 0 || repeats; }
};
// preview: the frame belongs to the preview stream. libomt flags every frame it sends a preview receiver as
// Preview, so only this tells a preview stream from a full stream sent to a preview receiver.
// encoder: the sender's encoder for a receiver to show, e.g. "hevc_amf (d3d11)"; omitted when empty.
std::string seqMetadata(uint64_t seq, AlphaPart alpha = {}, bool preview = false,
                        std::string_view encoder = {});
bool isPreviewStream(std::string_view metadata);
bool parseSeq(std::string_view metadata, uint64_t& out);  // false when the metadata carries no number
AlphaPart parseAlpha(std::string_view metadata);           // nothing set for a frame without VMX alpha
std::string_view parseEncoder(std::string_view metadata);  // empty when the source does not say

// Older receivers name neither stream, so their requests count as loss on both.
struct KeyframeAsk {
  bool full = false;
  bool preview = false;
  bool join = false;
};
std::string keyframeRequest(bool preview, bool join);
bool parseKeyframeRequest(std::string_view metadata, KeyframeAsk& out);

// Decides when the sender must force a keyframe (spec section 8). Time is passed in, so it is testable.
// Trouble (libomt dropped a frame for a slow receiver, or a receiver asked after losing one) forces a keyframe once
// a gap has passed since the last. The gap starts at 200 ms and doubles with each keyframe trouble forces, up to
// 2 s: every keyframe is a quality dip for every receiver, and one slow link keeps causing trouble. The first
// trouble after 2 s without any (the longest gap, so the link has had time to recover) starts again at 200 ms.
// An urgent request waits until 200 ms after the last keyframe. A join is served at once, but joins within
// 100 ms of a join keyframe share the next one at the end of that window. Neither changes the trouble gap.
class KeyframePolicy {
 public:
  // A backstop only: receivers ask for a keyframe when they join or lose a frame. Each periodic keyframe is a
  // bitrate spike or a quality dip on a two-frame rate buffer, so they are rare.
  static constexpr int64_t kPeriodicMs = 10'000;
  static constexpr int64_t kJoinCoalesceMs = 100;
  static constexpr int64_t kMinGapMs = 200;
  static constexpr int64_t kMaxGapMs = 2'000;
  static constexpr int64_t kQuietMs = kMaxGapMs;
  bool next(int64_t nowMs, uint64_t dropped, bool requested, bool urgent = false, bool join = false);

 private:
  bool first_ = true;
  bool pending_ = false;  // trouble not yet served
  bool urgent_ = false;
  bool joinPending_ = false;
  uint64_t dropped_ = 0;
  int64_t lastKeyMs_ = 0;
  int64_t lastJoinKeyMs_ = -kJoinCoalesceMs;
  int64_t troubleMs_ = 0;  // the last trouble
  int64_t gapMs_ = kMinGapMs;
};

// A fast path that failed is tried again after a delay, which doubles with each failure in a row.
class RetryGate {
 public:
  static constexpr int64_t kFirstMs = 30'000;
  static constexpr int64_t kMaxMs = 600'000;
  bool closed(int64_t nowMs) const;  // true while the fast path must not be tried
  void fail(int64_t nowMs);          // the path failed: closed for the current delay, and the delay doubles
  void succeed();                    // the path worked: the delay goes back to kFirstMs
  void latch();                      // closed for good (test hooks)

 private:
  bool latched_ = false;
  int64_t openMs_ = 0;  // closed while nowMs < openMs_
  int64_t delayMs_ = kFirstMs;
};

// Lowers an Hx sender's bitrate while libomt keeps dropping frames, and raises it again once they stop.
// Drops must go on for kTroubleMs before the first step, so a single burst changes nothing; after that the bitrate
// steps down at most once per kStepMs to kFloorPercent. kQuietMs without a rise ends the spell; kRecoverMs with no
// rise and no change steps it back up. A drop count that goes down is a new baseline.
class BitrateGovernor {
 public:
  static constexpr int kFloorPercent = 40;
  static constexpr int64_t kTroubleMs = 1'000;   // drops must go on this long before the first step down
  static constexpr int64_t kStepMs = 1'000;      // at most one step down per second
  static constexpr int64_t kQuietMs = 2'000;     // no drops this long ends a spell of trouble
  static constexpr int64_t kRecoverMs = 10'000;  // no drops and no change this long: one step up
  // Call once per coded frame with libomt's cumulative drop count. True when percent() changed.
  bool next(int64_t nowMs, uint64_t dropped);
  int percent() const { return percent_; }

 private:
  bool first_ = true;
  bool inTrouble_ = false;
  uint64_t dropped_ = 0;
  int percent_ = 100;
  int64_t troubleStartMs_ = 0;
  int64_t lastRiseMs_ = 0;
  int64_t lastChangeMs_ = 0;
};

struct ConnectionDrops {
  int64_t id = 0;
  bool preview = false;
  uint64_t dropped = 0;
};

// Each stream sees its own drops. The governor sees new full drops only when more than half of the
// receivers getting the full stream have dropped frames within the last kWindowMs.
class ReceiverCongestion {
 public:
  static constexpr int64_t kWindowMs = BitrateGovernor::kQuietMs;
  // Once per coded frame. While preview is off, preview receivers get the full stream.
  void update(int64_t nowMs, std::span<const ConnectionDrops> rows, bool previewRunning);
  uint64_t fullDropped() const { return fullDropped_; }
  uint64_t previewDropped() const { return previewDropped_; }
  uint64_t uplinkDropped() const { return uplinkDropped_; }
  uint64_t totalDropped() const { return fullDropped_ + previewDropped_; }

 private:
  struct Connection {
    int64_t id;
    bool preview;
    uint64_t baseline;
    std::optional<int64_t> lastDropMs;
  };
  std::vector<Connection> connections_;
  uint64_t fullDropped_ = 0;
  uint64_t previewDropped_ = 0;
  uint64_t uplinkDropped_ = 0;
};

// Whether a sender codes this video frame: only while a receiver is connected (encode on demand).
class IdleGate {
 public:
  static constexpr int64_t kWarmMs = 10'000;  // encoders stay open this long after the last receiver leaves
  enum class Step { Send, Resume, Skip, SkipAndClose };
  Step next(int64_t nowMs, bool receivers);

 private:
  bool idle_ = false;
  bool closed_ = false;
  int64_t spellStartedMs_ = 0;
};

struct Nv12 {
  int width = 0;
  int height = 0;
  std::vector<uint8_t> y;   // width * height
  std::vector<uint8_t> uv;  // width * height / 2, U and V interleaved
  // False when the planes hold limited-range values (luma 16-235), as a phone's HX stream decodes to. A picture
  // omthx makes for an app is full range.
  bool fullRange = true;
};

// A decoded picture handed to an Nv12 receiver must match its frame header: even, and wide and tall enough,
// with planes of at least the bytes the header needs. Throws std::invalid_argument otherwise.
void checkNv12Picture(const VideoFormat& format, const Nv12& in, const uint8_t* alpha);

// BGRA to the packed NV12 picture and back (spec section 7). Added in Task 3.
// An NV12 picture with any row strides into `out` (full range). Limited range is stretched to full.
void copyNv12(const VideoFormat& format, const uint8_t* y, int yStride, const uint8_t* uv, int uvStride, bool fullRange,
              Nv12& out);
// The pack functions stack alpha under the fill when `alphaOut` is null, and otherwise put the fill alone in `out`
// and the width * height alpha plane in `alphaOut`. The unpack functions read alpha from the width * height plane
// `alpha` when set, and from under the fill otherwise.

// UYVY (limited range) and, with alpha, its alpha plane to the packed NV12 picture, with no colour matrix:
// values are re-ranged by table and chroma rows averaged 4:2:2 to 4:2:0. Straight colour is premultiplied in YUV.
void packUyvy(const VideoFormat& format, const uint8_t* uyvy, int stride, const uint8_t* alpha, int alphaStride,
              bool premultiplied, Nv12& out, std::vector<uint8_t>* alphaOut = nullptr);
// Back to UYVY rows of width * 2 bytes, followed with alpha by the width * height alpha plane: the UYVA layout
// OMT and NDI share. Chroma rows repeat; colour stays premultiplied when there is alpha.
void unpackUyvy(const VideoFormat& format, const Nv12& in, std::vector<uint8_t>& uyva,
                const uint8_t* alpha = nullptr);

class Packer {
 public:
  Packer() = default;
  ~Packer();
  Packer(const Packer&) = delete;
  Packer& operator=(const Packer&) = delete;
  void pack(const VideoFormat& format, std::span<const uint8_t> bgra, bool premultiplied, Nv12& out,
            std::vector<uint8_t>* alphaOut = nullptr);
  void unpack(const VideoFormat& format, const Nv12& in, std::vector<uint8_t>& bgra,
              const uint8_t* alpha = nullptr);  // premultiplied when alpha; a limited-range picture is stretched

 private:
  void ensure(bool toNv12, int width, int height,
              bool fullRange = true);  // the converter for one direction, rebuilt on a size or range change
  SwsContext* toNv12_ = nullptr;
  SwsContext* toBgra_ = nullptr;
  int nv12Size_[2] = {};  // width and height of toNv12_
  int bgraSize_[2] = {};  // width and height of toBgra_
  bool bgraFullRange_ = true;  // the range toBgra_ was made for
  std::vector<uint8_t> scratch_;
};

// Preview, NDI's proxy stream: an Hx sender codes a second, smaller stream for receivers that asked for preview.
// 640 wide as NDI's (the source's width when narrower), the source's shape, even sizes; the fill only, no alpha.
VideoFormat previewFormat(const VideoFormat& source);

// Scales the top `height` rows of an NV12 picture (a stacked picture's fill) to out's size, bilinear.
class Shrinker {
 public:
  Shrinker() = default;
  ~Shrinker();
  Shrinker(const Shrinker&) = delete;
  Shrinker& operator=(const Shrinker&) = delete;
  void shrink(const Nv12& in, int width, int height, int outWidth, int outHeight, Nv12& out);

 private:
  SwsContext* sws_ = nullptr;
  int size_[4] = {};
};

struct Packet {
  std::vector<uint8_t> data;  // one access unit, Annex B
  bool keyframe = false;
};

// Hardware HEVC or H.264 through FFmpeg (src/encoder.cpp).
class Encoder {
 public:
  // gpuFrames: null for NV12 pictures in memory; else a D3D11 frames context, whose pictures encode() then takes
  // with encodeGpu. fullRange: the range the stream signals; false codes limited range, for tests of a phone's
  // stream. Throws std::runtime_error when no hardware encoder of this codec opens.
  Encoder(Codec codec, int width, int height, int fpsN, int fpsD, int64_t bitrate, AVBufferRef* gpuFrames = nullptr,
          bool fullRange = true);
  ~Encoder();
  Encoder(const Encoder&) = delete;
  Encoder& operator=(const Encoder&) = delete;
  static const std::vector<std::string>& order(Codec codec);
  Codec codec() const { return codec_; }
  const std::string& name() const { return name_; }
  // One packet per picture, normally this picture's: the call waits up to half a frame time for it. A picture
  // that takes longer comes out with the next call; packets come out in order.
  std::vector<Packet> encode(const Nv12& picture, bool forceKeyframe);
  std::vector<Packet> encodeGpu(const AVFrame* picture, bool forceKeyframe);  // a frame of gpuFrames

 private:
  std::vector<Packet> send(bool forceKeyframe);  // frame_ is set up
  int receive(std::vector<Packet>& out);
  void drain(std::chrono::steady_clock::time_point started, std::vector<Packet>& out);

  Codec codec_ = Codec::Hevc;
  AVCodecContext* ctx_ = nullptr;
  AVFrame* frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  std::string name_;
  int64_t index_ = 0;
  int64_t owed_ = 0;         // pictures sent whose packet has not come out yet
  int64_t frameUs_ = 16'667;  // one frame time: encode waits half of it for its own packet
  bool planar_ = false;      // libx265 takes YUV420P: NV12's chroma is split before encode
  bool fullRange_ = true;    // the range the stream signals
  std::vector<uint8_t> u_, v_;
  void* timer_ = nullptr;     // a high-resolution waitable timer for the short waits
};

// The alpha plane as one grey VMX plane, on the CPU (src/alpha.cpp). VMX is intra only: each frame stands alone.
class AlphaEncoder {
 public:
  AlphaEncoder(int width, int height, Quality quality);  // throws std::runtime_error when VMX refuses the size
  ~AlphaEncoder();
  AlphaEncoder(const AlphaEncoder&) = delete;
  AlphaEncoder& operator=(const AlphaEncoder&) = delete;
  static int vmxQuality(Quality quality);  // a fixed VMX quality per Quality, no bitrate targeting
  void encode(const uint8_t* plane, int stride, std::vector<uint8_t>& out);

 private:
  ::VMX_INSTANCE* vmx_ = nullptr;
  int width_ = 0;
  int height_ = 0;
};

class AlphaDecoder {
 public:
  AlphaDecoder() = default;
  ~AlphaDecoder();
  AlphaDecoder(const AlphaDecoder&) = delete;
  AlphaDecoder& operator=(const AlphaDecoder&) = delete;
  // On success, out is the width * height plane. On failure, out is empty.
  bool decode(std::span<const uint8_t> data, int width, int height, std::vector<uint8_t>& out);

 private:
  ::VMX_INSTANCE* vmx_ = nullptr;
  int width_ = 0;
  int height_ = 0;
};

enum class Decoded { Picture, NeedMore, Error };

// HEVC or H.264 through FFmpeg, D3D11 when the GPU offers it (src/decoder.cpp).
class Decoder {
 public:
  // software: no D3D11 device, threads instead; for a stream the GPU refused (see refused).
  explicit Decoder(Codec codec, bool software = false);
  ~Decoder();
  Decoder(const Decoder&) = delete;
  Decoder& operator=(const Decoder&) = delete;
  Codec codec() const { return codec_; }
  const std::string& name() const { return name_; }
  // timestamp travels with the access unit and comes back in outTimestamp with its picture.
  Decoded decode(std::span<const uint8_t> accessUnit, int64_t timestamp, Nv12& out, int64_t& outTimestamp);
  // The same, leaving the picture where the decoder put it: `out` gets a reference to a D3D11 frame, or to a
  // frame in memory when decoding runs in software.
  Decoded decodeFrame(std::span<const uint8_t> accessUnit, int64_t timestamp, AVFrame* out, int64_t& outTimestamp);
  // True once a decoder with a D3D11 device handed a picture back in memory: the GPU does not decode this stream,
  // and FFmpeg went on in software in the same context, on one thread (its default thread_count is 1). A
  // Decoder(codec, true) decodes it with threads.
  bool refused() const { return refused_; }

 private:
  Codec codec_ = Codec::Hevc;
  bool refused_ = false;
  AVCodecContext* ctx_ = nullptr;
  AVBufferRef* hw_ = nullptr;
  AVFrame* frame_ = nullptr;
  AVPacket* packet_ = nullptr;
  std::string name_;
};

// A decoded frame, from video or system memory, copied into an NV12 picture. False for a frame omthx cannot
// read (10-bit, 4:2:2, odd sizes) or a failed copy from video memory.
bool downloadNv12(const AVFrame* frame, Nv12& out);

// A decoded picture's range: full only when the stream says so. H.264 and HEVC define unspecified as limited.
bool isFullRange(const AVFrame* frame);

// What a Gpu receiver hands out: a reference to one decoded frame, freed with the last copy of the pointer.
struct GpuPicture {
  AVFrame* frame = nullptr;  // the fill, or with a stacked source the whole picture
  std::shared_ptr<const std::vector<uint8_t>> alpha;  // VMX alpha, decoded: the width * height plane; or null
  GpuPicture();
  ~GpuPicture();
  GpuPicture(const GpuPicture&) = delete;
  GpuPicture& operator=(const GpuPicture&) = delete;
  bool inVideoMemory() const;  // a D3D11 frame, rather than a software decoder's frame in memory
};

// BGRA in video memory to NV12 in video memory (BT.709, full range, as Packer makes in memory), with the D3D11
// video processor of the texture's own device (src/d3d11.cpp). Windows only; elsewhere convert throws.
class BgraToNv12 {
 public:
  BgraToNv12();
  ~BgraToNv12();
  BgraToNv12(const BgraToNv12&) = delete;
  BgraToNv12& operator=(const BgraToNv12&) = delete;
  // The texture's top-left width x height as a D3D11 NV12 frame from a pool on its device; the GpuPicture owns it.
  // Throws std::runtime_error when the device has no video processor or the conversion fails.
  void convert(void* texture, int width, int height, GpuPicture& out);

 private:
  struct Impl;
  std::unique_ptr<Impl> d_;
};

// Limited-range UYVY in memory to a full-range NV12 frame in video memory (BT.709), on this object's own D3D11
// device (src/d3d11.cpp). Windows only; elsewhere, or when the device cannot do it, convert throws
// std::runtime_error. The picture's top-left width x height is the frame; rows of the input are `stride` bytes
// apart, and the GpuPicture owns the frame.
class UyvyToNv12 {
 public:
  UyvyToNv12();
  ~UyvyToNv12();
  UyvyToNv12(const UyvyToNv12&) = delete;
  UyvyToNv12& operator=(const UyvyToNv12&) = delete;
  void convert(const uint8_t* uyvy, int stride, int width, int height, GpuPicture& out);

 private:
  struct Impl;
  std::unique_ptr<Impl> d_;
};

// Scales the top-left width x height of an NV12 frame in video memory (decoded, or made by BgraToNv12 or
// UyvyToNv12) to an outWidth x outHeight NV12 frame from a pool on the same device, with that device's video
// processor (src/d3d11.cpp): the preview of a GPU picture without copying the full picture to memory. The
// GpuPicture owns the frame. Throws std::runtime_error when the device cannot; elsewhere than Windows, always.
class GpuShrinker {
 public:
  GpuShrinker();
  ~GpuShrinker();
  GpuShrinker(const GpuShrinker&) = delete;
  GpuShrinker& operator=(const GpuShrinker&) = delete;
  void shrink(const AVFrame* in, int width, int height, int outWidth, int outHeight, GpuPicture& out);

 private:
  struct Impl;
  std::unique_ptr<Impl> d_;
};

// Brings decoded D3D11 pictures to memory without waiting on each copy (src/d3d11.cpp). push queues a picture's
// copy to a staging texture, converted to BGRA on the GPU when asked. take hands pictures out in order, none
// skipped: a picture whose copy finishes within half a frame goes out at once (a fast GPU: no added delay), one
// that does not goes out with the next call (a slow GPU: one frame of delay, the copy overlapping the app's use
// of the picture before).
// take(wait = true) can wait for the oldest in-flight picture beyond the half-frame budget.
// Both modes stop polling by the supplied deadline and leave unfinished copies pending.
// Windows only: elsewhere accepts is false.
class Readback {
 public:
  struct Picture {
    VideoFormat format;
    int64_t timestamp = 0;
    bool bgra = false;  // true: the picture is in take's bgra, else in its nv12
    bool fullRange = true;  // the source picture's range; a bgra picture is always full range
    std::chrono::steady_clock::time_point started{};  // when its decode began, for the decode time
  };
  Readback();
  ~Readback();
  Readback(const Readback&) = delete;
  Readback& operator=(const Readback&) = delete;
  static bool accepts(const AVFrame* frame);  // an NV12 frame in video memory
  // Throws std::runtime_error when the GPU refuses: no video processor for BGRA, or a failed copy.
  void push(const AVFrame* frame, const VideoFormat& format, int64_t timestamp, bool bgra,
            std::chrono::steady_clock::time_point started);
  bool take(bool wait, std::chrono::steady_clock::time_point deadline, Nv12& nv12, std::vector<uint8_t>& bgra,
            Picture& out);  // throws std::runtime_error on GPU failure
  bool pending() const;
  void clear();  // discard copies still queued when the source session changes
  void nap();  // about 200 us, for a caller polling take

 private:
  struct Impl;
  std::unique_ptr<Impl> d_;
};

}  // namespace omthx
