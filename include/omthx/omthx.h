#pragma once
// OMT-HX: one sender and one receiver for plain OMT (VMX) and OMT-HX (HEVC or H.264 inside OMT).
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

// omthx.dll by default, as in the binary release. Building omthx from source into your program, define
// OMTHX_STATIC (OMT-HX's CMake target omthx does it for you).
#if defined(OMTHX_STATIC)
#define OMTHX_API
#elif defined(_WIN32)
#if defined(OMTHX_BUILD_DLL)
#define OMTHX_API __declspec(dllexport)
#else
#define OMTHX_API __declspec(dllimport)
#endif
#elif defined(OMTHX_BUILD_DLL)
#define OMTHX_API __attribute__((visibility("default")))
#else
#define OMTHX_API
#endif
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4251)  // std:: members of exported classes: callers use the same MSVC runtime
#endif

namespace omthx {

enum class Mode { Full, Hx };  // Full = plain OMT with VMX; Hx = HEVC or H.264 inside OMT
enum class Quality { Low, Medium, High };
enum class Codec { Hevc, H264 };  // the video codec of an Hx source

struct VideoFormat {
  int width = 0;  // the picture as displayed
  int height = 0;
  int fpsN = 60;
  int fpsD = 1;
  bool alpha = false;
  bool operator==(const VideoFormat&) const = default;
};

struct Tally {
  bool preview = false;
  bool program = false;
  bool operator==(const Tally&) const = default;
};

struct SenderStats {
  std::string encoder;         // "vmx", "hevc_amf", "h264_nvenc", ...
  uint64_t framesSent = 0;
  uint64_t keyframes = 0;      // Hx only
  uint64_t bytesSent = 0;      // wire bytes, summed over all receivers
  uint64_t framesDropped = 0;  // summed over all video receivers
  double lastEncodeMs = 0;     // Hx only: pack and encode of the last frame
  int connections = 0;
  // From sending a frame to a receiver handing it to its app, plus the receiver's short reply, timed on this PC's
  // clock alone: the end-to-end delay without synchronised clocks. -1 until a receiver has replied; with several
  // receivers, the latest reply. Receivers reply about four times a second.
  double roundTripMs = -1;
  // Video frames not coded or sent because nobody was connected (kept last: earlier fields keep their offsets).
  uint64_t framesIdle = 0;
  // The latest path this sender gave up on and why, e.g. "d3d11 encode: <reason>"; that path is retried later, after
  // a delay that doubles from 30 s to 10 min; empty when none (kept last).
  std::string lastFallback;
  // Hx only: the full stream's bitrate as a percentage of the one asked for, lowered while receivers keep dropping
  // frames and raised again once they stop. 100 when at full rate (kept last).
  int bitratePercent = 100;
};

// What a Receiver hands back.
// Bgra and Uyvy: decoded pictures in memory. Uyvy keeps the 4:2:2 picture VMX and NDI carry, for an app that passes
// video on. Gpu: an HX picture stays in video memory (VideoFrame::gpu) and a plain OMT picture arrives as Uyvy;
// Sender::sendVideo(frame) re-codes it without a copy to memory. Coded: nothing is decoded; read the frames as the
// source sent them with receiveCoded, and send them on with Sender::sendCoded.
enum class PixelFormat { Bgra, Uyvy, Gpu, Coded, Nv12 };

struct GpuPicture;  // a decoded HX picture in video memory, with its alpha picture if any; opaque

struct VideoFrame {
  VideoFormat format;
  bool premultiplied = false;
  int64_t timestamp = 0;
  std::vector<uint8_t> bgra;  // Bgra receivers: width * height * 4
  // Uyvy receivers, and plain OMT on Gpu receivers: UYVY (BT.709, 16-235), rows of width * 2 bytes, then with
  // alpha the width * height alpha plane: OMT's and NDI's UYVA layout.
  std::vector<uint8_t> uyvy;
  // Nv12 receivers: full-range BT.709 planes, valid until the next receiveVideo call. Y is width * height bytes
  // and UV width * height / 2, both with rows of width bytes. A limited-range picture is stretched to full; an Hx
  // source's full-range one is the decoder's own, with no copy; a plain OMT source's are packed from libomt's
  // UYVY. No alpha: a source's alpha, if any, is dropped.
  // When set, the planes always match format: an even size, Y width * height bytes, UV width * height / 2.
  // A frame whose picture does not match its header is dropped.
  const uint8_t* nv12Y = nullptr;
  const uint8_t* nv12UV = nullptr;
  // Gpu receivers, HX sources: the picture, set; otherwise null. Hold only a few at a time: they are the
  // decoder's own surfaces.
  std::shared_ptr<const GpuPicture> gpu;
  // A Gpu picture's range: false when it holds limited-range values (a phone's stream), which download() stretches.
  // Bgra, Uyvy and Nv12 outputs are always full range (kept last).
  bool fullRange = true;
};

// One coded video frame as the source sent it, for an app that republishes a source without re-coding it.
struct CodedFrame {
  Mode mode = Mode::Full;     // Full: one VMX frame; Hx: one HEVC or H.264 access unit
  Codec codec = Codec::Hevc;  // Hx only
  VideoFormat format;
  bool keyframe = true;       // VMX frames are all keyframes
  uint64_t seq = 0;           // Hx: the frame's number; the next Sender passes it on, so a gap stays visible
  // Hx with alpha: the last alphaBytes bytes of data are the frame's VMX alpha, the rest the fill's access unit.
  // alphaRepeats: the frame carries no alpha and the previous frame's holds. Both unset when alpha, if any, is
  // stacked under the fill (sources before 2026-10-21). sendCoded passes both on.
  size_t alphaBytes = 0;
  bool alphaRepeats = false;
  int64_t timestamp = 0;
  int flags = 0;              // OMT's video flags and colour space, as they came: pass them on untouched
  int colorSpace = 0;
  std::vector<uint8_t> data;
  std::string encoder;        // Hx: the source's encoder as it reported it, which sendCoded passes on; or empty
};

// One OMT source. sendVideo and sendAudio may run on two threads, but each must stay on its own.
// While nobody is connected the sends return at once: no pixels are packed, coded or handed to libomt; the first
// frame after a receiver connects is a keyframe, and the Hx encoder stays open for 10 s of idleness.
// In Mode::Hx, while a receiver asks for preview, the sendVideo calls also code a small preview stream for it.
// hasReceivers, requestKeyframe, keyframeRequested, tally and stats are safe from any thread.
class OMTHX_API Sender {
 public:
  // codec picks the Hx video codec and is ignored in Mode::Full. The receiver needs no setting.
  Sender(const std::string& name, Mode mode, Quality quality, Codec codec = Codec::Hevc);
  ~Sender();
  Sender(const Sender&) = delete;
  Sender& operator=(const Sender&) = delete;

  // bgra: width * height * 4 bytes, top row first. premultiplied says how the colour relates to its alpha.
  // timestamp: OMT units, 10,000,000 per second. A frame the app skips leaves a larger step, which is fine:
  // the receiver keeps playing, as the coded stream has no hole.
  void sendVideo(const VideoFormat& format, std::span<const uint8_t> bgra, bool premultiplied, int64_t timestamp);
  // Without alpha: an NV12 picture (BT.709) with no colour conversion, the cheap path for an app that already
  // has NV12. Hx hands it to the encoder; Full hands it to VMX, limited range only (fullRange false, 16-235;
  // a full-range picture throws std::invalid_argument). Strides are in bytes.
  void sendVideoNv12(const VideoFormat& format, const uint8_t* y, int yStride, const uint8_t* uv, int uvStride,
                     bool fullRange, int64_t timestamp);
  // Either mode: 8-bit 4:2:2 UYVY (BT.709, 16-235), even width, rows `stride` bytes apart. With format.alpha,
  // `alpha` is a width * height plane, rows `alphaStride` bytes apart, full range; otherwise it is ignored.
  // Full hands it to VMX as it is (no conversion; zero copy when the alpha plane follows the UYVY plane with
  // stride / 2, as in OMT's and NDI's UYVA). Hx makes the NV12 picture without a colour matrix.
  void sendVideoUyvy(const VideoFormat& format, const uint8_t* uyvy, int stride, const uint8_t* alpha,
                     int alphaStride, bool premultiplied, int64_t timestamp);
  // Windows: a BGRA or RGBA picture already in video memory, an ID3D11Texture2D (B8G8R8A8 or R8G8B8A8, full range,
  // alpha ignored) at least format's size, read from its top-left corner. The texture's device converts it to NV12
  // (the device's immediate context is made multithread-protected) and, in Hx, the GPU encoder codes it there; an
  // encoder that takes no D3D11 pictures gets it through memory. The texture can be reused once this returns.
  // Without alpha. Throws std::runtime_error elsewhere, when the device has no video processor, or when the
  // processor cannot read the texture's format.
  void sendVideoD3D11(const VideoFormat& format, void* texture, int64_t timestamp);
  // Sends what a Receiver handed back, whichever picture it holds, at frame.timestamp. A Gpu picture to an Hx
  // sender is encoded where it is, in video memory, when the GPU encoder takes it, and through memory otherwise.
  void sendVideo(const VideoFrame& frame);
  // Sends a coded frame on untouched, whatever this sender's mode (no encoder runs). A sender may switch between
  // coded frames and pictures: after pictures, the next coded frame asks its source for a keyframe; after coded
  // frames, the first picture is coded as a keyframe. Keyframe requests from this sender's receivers show in
  // keyframeRequested.
  void sendCoded(const CodedFrame& frame);
  // True once after a receiver of this source asked for a keyframe, or lost a frame on its link: a relay passes
  // it to its own source with Receiver::requestKeyframe. Only sendCoded collects them; a sender woken from idle
  // also reports one, so the frame its new receiver gets is a keyframe.
  bool keyframeRequested();
  // planar: all samples of channel 0, then all of channel 1, and so on.
  void sendAudio(std::span<const float> planar, int sampleRate, int channels, int64_t timestamp);
  void requestKeyframe();  // the next frame is coded as a keyframe (at most one per 200 ms)
  // True while a video receiver is connected (full or preview, a probe's included; an audio-only connection does
  // not count, and video is not coded for it); cached, refreshed at most
  // every 100 ms. Safe from any thread.
  bool hasReceivers();
  Tally tally();
  SenderStats stats();
  std::string address() const;  // "HOSTNAME (name)", the string a Receiver connects to

 private:
  struct Impl;
  std::unique_ptr<Impl> d_;
};

// Fills frame.bgra or frame.uyvy (pixels Bgra or Uyvy) from frame.gpu, for a Gpu receiver's app that also
// needs the picture in memory. False when frame.gpu is null or the copy fails. A limited-range Gpu picture
// (frame.fullRange false) is stretched to full, so both targets come out full range.
OMTHX_API bool download(VideoFrame& frame, PixelFormat pixels);

// Decodes coded frames from a Coded receiver into pictures, as a Receiver of `pixels` would hand them back.
// One thread at a time. Feed frames in order; after a gap, call reset().
class OMTHX_API FrameDecoder {
 public:
  // Uyvy or Nv12, with the meanings a Receiver of that format gives; others throw invalid_argument.
  explicit FrameDecoder(PixelFormat pixels = PixelFormat::Uyvy);
  ~FrameDecoder();
  FrameDecoder(const FrameDecoder&) = delete;
  FrameDecoder& operator=(const FrameDecoder&) = delete;
  // False: no picture yet (waiting for a keyframe, the decoder filling its pipeline, or a bad frame).
  bool decode(const CodedFrame& frame, VideoFrame& out);
  void reset();  // forget the stream: the next picture comes from a keyframe
  std::string name() const;  // "vmx", "hevc (d3d11va)", ... ; empty before the first frame

 private:
  struct Impl;
  std::unique_ptr<Impl> d_;
};

struct AudioFrame {
  int sampleRate = 0;
  int channels = 0;
  int samples = 0;  // per channel
  int64_t timestamp = 0;
  std::vector<float> planar;
};

struct ReceiverStats {
  Mode mode = Mode::Full;        // what the source is sending
  Codec codec = Codec::Hevc;     // Hx only: which codec the source is sending
  std::string decoder;           // "vmx", "hevc (d3d11va)", "h264 (software)", "none" (Coded), ...
  std::string encoder;           // the source's own encoder, "hevc_amf (d3d11)", ...; empty when it does not say
  uint64_t framesReceived = 0;   // pictures or coded frames handed to the caller
  uint64_t framesDiscarded = 0;  // Hx frames dropped while waiting for a keyframe
  uint64_t bytesReceived = 0;    // wire bytes
  double lastDecodeMs = 0;       // Hx only: decode and unpack of the last frame
  // The latest path this receiver gave up on and why, e.g. "gpu readback: <reason>"; that path is retried later,
  // after a delay that doubles from 30 s to 10 min; empty when none (kept last).
  std::string lastFallback;
};

// Reads one OMT source in either mode. receiveVideo (or receiveCoded) and receiveAudio may run on two threads,
// but each must stay on its own. requestKeyframe is safe from any thread.
class OMTHX_API Receiver {
 public:
  // preview: a small picture for multiviews, as NDI's lowest bandwidth: a plain OMT source sends its VMX preview,
  // an Hx source a second stream about 640 wide (the fill only, without alpha), or its full stream when it is
  // older than this version or relays coded frames. VideoFrame::format is the size of the picture handed back.
  // Coded receivers ignore it.
  explicit Receiver(const std::string& address, PixelFormat pixels = PixelFormat::Bgra, bool preview = false);
  ~Receiver();
  Receiver(const Receiver&) = delete;
  Receiver& operator=(const Receiver&) = delete;

  // False means no picture yet: a timeout, or a frame discarded while waiting for a keyframe. Call again.
  // Coded receivers: always false; use receiveCoded.
  bool receiveVideo(VideoFrame& out, int timeoutMs);
  // Coded receivers only. HX frames start at a keyframe and, after a lost frame, wait for the next one, as
  // receiveVideo does; so the frames handed back always decode.
  bool receiveCoded(CodedFrame& out, int timeoutMs);
  bool receiveAudio(AudioFrame& out, int timeoutMs);
  void requestKeyframe();  // asks an Hx source for a keyframe, at most once per 200 ms
  // Switches between the preview and the full picture without reconnecting, as a multiview tile going to program.
  // An Hx stream restarts at its next keyframe, which the switch asks for. Coded receivers ignore it.
  void setPreview(bool preview);
  void setTally(Tally tally);
  ReceiverStats stats();

 private:
  // One call budget is reused across look-ahead and recursive catch-up.
  bool receiveOne(VideoFrame& out, int timeoutMs, std::chrono::steady_clock::time_point deadline);
  struct Impl;
  std::unique_ptr<Impl> d_;
};

// Names of the OMT sources seen on the network so far. Discovery needs a second or two after start.
OMTHX_API std::vector<std::string> discover();

// What a source sends, read from the header of one of its video frames.
struct SourceInfo {
  Mode mode = Mode::Full;
  Codec codec = Codec::Hevc;  // Hx only
  VideoFormat format;          // the picture at its full size
};

// Connects to one source for at most timeoutMs, reads the header of its first video frame, and disconnects.
// Nothing is decoded and no keyframe is asked for: a plain OMT sender sends this receiver only its small
// preview, an Hx sender its stream as it is. The sender's tally is not touched.
// False when no picture arrived in time. libomt drops a frame in a format it does not know, so a source
// sending one also gives false.
OMTHX_API bool probe(const std::string& address, int timeoutMs, SourceInfo& out);

}  // namespace omthx

#ifdef _MSC_VER
#pragma warning(pop)
#endif
