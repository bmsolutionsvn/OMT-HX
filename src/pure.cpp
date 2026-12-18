#include "codec.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <execution>
#include <iterator>
#include <stdexcept>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

namespace omthx {

int64_t targetBitrate(const VideoFormat& f, Quality q, Codec codec) {
  static constexpr double kBitsPerPixel[] = {0.12, 0.24, 0.40};
  double bits = kBitsPerPixel[static_cast<int>(q)] * f.width * f.height * f.fpsN / f.fpsD;
  if (f.alpha) bits *= 1.25;
  if (codec == Codec::H264) bits *= 1.4;  // H.264 needs more bits than HEVC for the same picture
  return std::llround(bits);
}

int64_t fillBitrate(const VideoFormat& f, Quality q, Codec codec) {
  VideoFormat opaque = f;
  opaque.alpha = false;
  return targetBitrate(opaque, q, codec);
}

int codecTag(Codec codec) { return codec == Codec::H264 ? kCodecH264 : kCodecHevc; }

bool codecFromTag(int tag, Codec& out) {
  if (tag == kCodecHevc) {
    out = Codec::Hevc;
    return true;
  }
  if (tag == kCodecH264) {
    out = Codec::H264;
    return true;
  }
  return false;
}

const char* codecName(Codec codec) { return codec == Codec::H264 ? "h264" : "hevc"; }

namespace {
// Calls fn(type) for each NAL unit and stops at the first true.
// The type sits in a different place in each codec's NAL header byte.
template <typename F>
bool anyNal(Codec codec, std::span<const uint8_t> d, F fn) {
  for (size_t i = 0; i + 3 < d.size(); ++i) {
    if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
      const int header = d[i + 3];
      if (fn(codec == Codec::H264 ? (header & 0x1F) : ((header >> 1) & 0x3F))) return true;
      i += 2;
    }
  }
  return false;
}
}  // namespace

bool hasNalType(Codec codec, std::span<const uint8_t> d, int type) {
  return anyNal(codec, d, [type](int t) { return t == type; });
}

// The pictures a decoder can start from: HEVC types 16 to 23, H.264 type 5 (IDR).
bool isKeyframe(Codec codec, std::span<const uint8_t> d) {
  return anyNal(codec, d, [codec](int t) { return codec == Codec::H264 ? t == 5 : (t >= 16 && t <= 23); });
}

int alphaTop(int height) { return (height + 15) / 16 * 16; }

int codedHeight(const VideoFormat& f) { return f.alpha ? 2 * alphaTop(f.height) : f.height; }

bool vmxAlphaFits(const VideoFormat& f) {
  return f.width >= 16 && f.height >= 16 && f.width <= 7680 && f.height <= 4320 && f.width % 2 == 0;
}

bool isGap(int64_t previous, int64_t current, int fpsN, int fpsD) {
  if (fpsN <= 0 || fpsD <= 0) return false;
  const int64_t frame = 10'000'000LL * fpsD / fpsN;
  const int64_t step = current - previous;
  return step <= 0 || step > frame + frame / 2;
}

std::string seqMetadata(uint64_t seq, AlphaPart alpha, bool preview, std::string_view encoder) {
  std::string m = "<OMTHX Seq=\"" + std::to_string(seq) + "\"";
  if (alpha.bytes) {
    m += " Alpha=\"" + std::to_string(alpha.bytes) + "\"";
  } else if (alpha.repeats) {
    m += " Alpha=\"same\"";
  }
  if (preview) m += " Preview=\"true\"";
  if (!encoder.empty()) m += " Enc=\"" + std::string(encoder) + "\"";
  return m + " />";
}

bool isPreviewStream(std::string_view m) {
  return m.find("<OMTHX ") != std::string_view::npos && m.find(" Preview=\"true\"") != std::string_view::npos;
}

bool parseSeq(std::string_view m, uint64_t& out) {
  static constexpr std::string_view kKey = "<OMTHX Seq=\"";
  const size_t at = m.find(kKey);
  if (at == std::string_view::npos) return false;
  const char* first = m.data() + at + kKey.size();
  const auto [end, ec] = std::from_chars(first, m.data() + m.size(), out);
  return ec == std::errc() && end != first && end < m.data() + m.size() && *end == '"';
}

AlphaPart parseAlpha(std::string_view m) {
  static constexpr std::string_view kKey = " Alpha=\"";
  AlphaPart out;
  const size_t element = m.find("<OMTHX ");
  if (element == std::string_view::npos) return out;
  const size_t at = m.find(kKey, element);
  if (at == std::string_view::npos || at > m.find("/>", element)) return out;  // only inside the OMTHX element
  const std::string_view value = m.substr(at + kKey.size());
  if (value.starts_with("same\"")) {
    out.repeats = true;
    return out;
  }
  size_t bytes = 0;
  const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), bytes);
  if (ec == std::errc() && end != value.data() && end < value.data() + value.size() && *end == '"') out.bytes = bytes;
  return out;
}

std::string_view parseEncoder(std::string_view m) {
  static constexpr std::string_view kKey = " Enc=\"";
  const size_t element = m.find("<OMTHX ");
  if (element == std::string_view::npos) return {};
  const size_t at = m.find(kKey, element);
  if (at == std::string_view::npos || at > m.find("/>", element)) return {};
  const size_t start = at + kKey.size();
  const size_t end = m.find('"', start);
  if (end == std::string_view::npos) return {};
  return m.substr(start, end - start);
}

std::string keyframeRequest(bool preview, bool join) {
  std::string m = "<OMTHX Keyframe=\"true\"";  // older senders recognise this prefix
  m += preview ? " Stream=\"preview\"" : " Stream=\"full\"";
  m += join ? " Reason=\"join\" />" : " Reason=\"loss\" />";
  return m;
}

bool parseKeyframeRequest(std::string_view m, KeyframeAsk& out) {
  const size_t element = m.find("<OMTHX Keyframe=\"true\"");
  if (element == std::string_view::npos) return false;
  const size_t end = m.find("/>", element);
  if (end == std::string_view::npos) return false;
  const std::string_view tag = m.substr(element, end - element);
  if (tag.find(" Stream=\"") == std::string_view::npos) {
    out = {true, true, false};
    return true;
  }
  const bool full = tag.find(" Stream=\"full\"") != std::string_view::npos;
  const bool preview = tag.find(" Stream=\"preview\"") != std::string_view::npos;
  if (full == preview) return false;
  out = {full, preview, tag.find(" Reason=\"join\"") != std::string_view::npos};
  return true;
}

bool KeyframePolicy::next(int64_t nowMs, uint64_t dropped, bool requested, bool urgent, bool join) {
  if (dropped > dropped_ || requested) {
    if (nowMs - troubleMs_ >= kQuietMs) gapMs_ = kMinGapMs;  // the first trouble after a quiet spell
    troubleMs_ = nowMs;
    pending_ = true;
  }
  dropped_ = dropped;
  urgent_ = urgent_ || urgent;
  joinPending_ = joinPending_ || join;
  const bool serveJoin = joinPending_ && nowMs - lastJoinKeyMs_ >= kJoinCoalesceMs;
  const int64_t since = nowMs - lastKeyMs_;
  const bool key = first_ || serveJoin || since >= kPeriodicMs || (urgent_ && since >= kMinGapMs) ||
                   (pending_ && since >= gapMs_);
  if (key) {
    joinPending_ = false;  // any keyframe serves a waiting join
    if (serveJoin) {
      lastJoinKeyMs_ = nowMs;
    } else if (pending_ && !urgent_ && !first_) {
      // Trouble forced this one: should more come, the next waits twice as long.
      gapMs_ = std::min(2 * gapMs_, kMaxGapMs);
    }
    first_ = false;
    pending_ = false;
    urgent_ = false;
    lastKeyMs_ = nowMs;
  }
  return key;
}

bool RetryGate::closed(int64_t nowMs) const {
  return latched_ || nowMs < openMs_;
}

void RetryGate::fail(int64_t nowMs) {
  openMs_ = nowMs + delayMs_;
  delayMs_ = std::min(2 * delayMs_, kMaxMs);
}

void RetryGate::succeed() {
  delayMs_ = kFirstMs;
}

void RetryGate::latch() {
  latched_ = true;
}

bool BitrateGovernor::next(int64_t nowMs, uint64_t dropped) {
  if (first_) {
    first_ = false;
    dropped_ = dropped;
    lastRiseMs_ = lastChangeMs_ = nowMs;
    return false;
  }
  if (inTrouble_ && nowMs - lastRiseMs_ >= kQuietMs) inTrouble_ = false;  // the spell ended
  const bool rose = dropped > dropped_;
  dropped_ = dropped;  // a count that went down is the new baseline, with no step
  if (rose) {
    if (!inTrouble_) {
      inTrouble_ = true;
      troubleStartMs_ = nowMs;
    }
    lastRiseMs_ = nowMs;
  }
  const int before = percent_;
  if (rose && nowMs - troubleStartMs_ >= kTroubleMs && nowMs - lastChangeMs_ >= kStepMs) {
    percent_ = std::max(kFloorPercent, percent_ * 3 / 4);
  } else if (!rose && nowMs - lastRiseMs_ >= kRecoverMs && nowMs - lastChangeMs_ >= kRecoverMs) {
    percent_ = std::min(100, percent_ + 20);
  }
  if (percent_ != before) lastChangeMs_ = nowMs;
  return percent_ != before;
}

void ReceiverCongestion::update(int64_t nowMs, std::span<const ConnectionDrops> rows, bool previewRunning) {
  size_t full = 0, troubled = 0;
  uint64_t newFull = 0;
  // Keep the connections in snapshot order so a stable set takes one comparison per row.
  size_t seen = 0;
  for (const auto& row : rows) {
    const bool preview = previewRunning && row.preview;
    size_t i = seen;
    while (i < connections_.size() && connections_[i].id != row.id) ++i;
    if (i == connections_.size()) connections_.push_back({row.id, preview, row.dropped, {}});
    if (i != seen) std::swap(connections_[seen], connections_[i]);
    auto& connection = connections_[seen++];

    // A stream change keeps the baseline, but trouble on the old stream stays there.
    if (connection.preview != preview || row.dropped < connection.baseline) connection.lastDropMs.reset();
    const uint64_t delta = row.dropped > connection.baseline ? row.dropped - connection.baseline : 0;
    connection.preview = preview;
    connection.baseline = row.dropped;
    if (delta) connection.lastDropMs = nowMs;
    if (preview) {
      previewDropped_ += delta;
    } else {
      newFull += delta;
      ++full;
      if (connection.lastDropMs && nowMs - *connection.lastDropMs < kWindowMs) ++troubled;
    }
  }
  connections_.resize(seen);  // forget connections missing from this snapshot
  fullDropped_ += newFull;
  if (troubled > full / 2) uplinkDropped_ += newFull;
}

IdleGate::Step IdleGate::next(int64_t nowMs, bool receivers) {
  if (receivers) {
    if (!idle_) return Step::Send;
    idle_ = false;
    return Step::Resume;
  }
  if (!idle_) {
    idle_ = true;
    closed_ = false;
    spellStartedMs_ = nowMs;
  } else if (!closed_ && nowMs - spellStartedMs_ >= kWarmMs) {
    closed_ = true;
    return Step::SkipAndClose;
  }
  return Step::Skip;
}

uint8_t mulDiv255(unsigned value, unsigned alpha) {
  const unsigned x = value * alpha + 128;  // round(x / 255) without a divide: exact for x up to 255 * 255
  return static_cast<uint8_t>((x + (x >> 8)) >> 8);
}

namespace {
constexpr int kThreads = 8;  // bands of rows for the CPU passes, and swscale's slice threads

// ponytail: swscale's own slice threads halve the 1080p BGRA <-> NV12 pass (measured 7.1 to 2.7 ms, 8 threads).
SwsContext* makeConverter(int w, int h, AVPixelFormat from, AVPixelFormat to, bool srcFullRange) {
  SwsContext* c = sws_alloc_context();
  if (!c) throw std::runtime_error("cannot create the colour converter");
  av_opt_set_int(c, "srcw", w, 0);
  av_opt_set_int(c, "srch", h, 0);
  av_opt_set_int(c, "src_format", from, 0);
  av_opt_set_int(c, "dstw", w, 0);
  av_opt_set_int(c, "dsth", h, 0);
  av_opt_set_int(c, "dst_format", to, 0);
  av_opt_set_int(c, "sws_flags", SWS_BILINEAR, 0);
  av_opt_set_int(c, "threads", kThreads, 0);
  av_opt_set_int(c, "src_range", srcFullRange ? 1 : 0, 0);  // full range out, so only the source's varies
  av_opt_set_int(c, "dst_range", 1, 0);
  if (sws_init_context(c, nullptr, nullptr) < 0) {
    sws_freeContext(c);
    throw std::runtime_error("cannot create the colour converter");
  }
  const int* bt709 = sws_getCoefficients(SWS_CS_ITU709);
  sws_setColorspaceDetails(c, bt709, srcFullRange ? 1 : 0, bt709, 1, 0, 1 << 16, 1 << 16);
  return c;
}

void borrowed(void*, uint8_t*) {}  // the buffer belongs to the caller

// sws_scale_frame, not sws_scale: only the frame call uses the slice threads. The frames borrow the buffers
// through references that free nothing; a destination without references would get buffers of its own.
void convert(SwsContext* c, int w, int h, AVPixelFormat from, uint8_t* const src[2], const int srcStride[2],
             AVPixelFormat to, uint8_t* const dst[2], const int dstStride[2], bool srcFullRange) {
  AVFrame* in = av_frame_alloc();
  AVFrame* out = av_frame_alloc();
  auto borrow = [&](AVFrame* f, AVPixelFormat format, uint8_t* const data[2], const int stride[2]) {
    f->format = format;
    f->width = w;
    f->height = h;
    f->color_range = AVCOL_RANGE_JPEG;
    f->colorspace = AVCOL_SPC_BT709;
    for (int i = 0; i < 2 && data[i]; ++i) {
      f->data[i] = data[i];
      f->linesize[i] = stride[i];
      f->buf[i] = av_buffer_create(data[i], static_cast<size_t>(stride[i]) * h, borrowed, nullptr, 0);
    }
  };
  borrow(in, from, src, srcStride);
  in->color_range = srcFullRange ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
  borrow(out, to, dst, dstStride);
  const bool wrapped = in->buf[0] && out->buf[0] && (!dst[1] || out->buf[1]) && (!src[1] || in->buf[1]);
  const int rc = wrapped ? sws_scale_frame(c, out, in) : AVERROR(ENOMEM);
  av_frame_free(&in);
  av_frame_free(&out);
  if (rc < 0) throw std::runtime_error("the colour conversion failed");
}

// Runs fn(first, end) over `rows` split into kThreads bands on the thread pool.
template <typename F>
void inBands(int rows, F fn) {
  static constexpr int kBands[] = {0, 1, 2, 3, 4, 5, 6, 7};
  static_assert(std::size(kBands) == kThreads);
  std::for_each(std::execution::par, std::begin(kBands), std::end(kBands),
                [&](int b) { fn(rows * b / kThreads, rows * (b + 1) / kThreads); });
}

void checkSize(const VideoFormat& f) {
  if (f.width < 2 || f.height < 2 || f.width % 2 || f.height % 2)
    throw std::invalid_argument("width and height must be even and at least 2");
}

uint8_t scale(unsigned colour, unsigned alpha) { return mulDiv255(colour, alpha); }

// Chroma premultiplied in YUV: the distance from neutral is scaled, which equals scaling R, G and B.
uint8_t scaleChroma(int chroma, int alpha) {
  const int d = chroma - 128;
  return static_cast<uint8_t>(d >= 0 ? 128 + mulDiv255(d, alpha) : 128 - mulDiv255(-d, alpha));
}

using Table = std::array<uint8_t, 256>;
// (i - offsetIn) * num / den + offsetOut, rounded half up, in integers: values such as chroma 16 land exactly
// on .5, where floating point rounds either way depending on whether the compiler fuses the multiply-add (ARM).
Table makeTable(int offsetIn, int num, int den, int offsetOut) {
  Table t{};
  for (int i = 0; i < 256; ++i) {
    const int v = 2 * (i - offsetIn) * num + (2 * offsetOut + 1) * den;  // twice the value plus a half, over 2 * den
    const int q = v >= 0 ? v / (2 * den) : -((-v + 2 * den - 1) / (2 * den));  // floor division
    t[i] = static_cast<uint8_t>(std::clamp(q, 0, 255));
  }
  return t;
}
// Limited range (luma 16-235, chroma 16-240) to the full range the stream carries, and back.
const Table kLumaToFull = makeTable(16, 255, 219, 0);
const Table kChromaToFull = makeTable(128, 255, 224, 128);
const Table kLumaToLimited = makeTable(0, 219, 255, 16);
const Table kChromaToLimited = makeTable(128, 224, 255, 128);

// The rows under the fill of an alpha picture repeat its last row, the alpha picture below holds `a` as
// brightness with neutral colour, and the rows under it repeat its last row (spec section 7).
// `a` is the first alpha value; values are `step` bytes apart and rows `rowStride` bytes apart.
void stackAlpha(const VideoFormat& f, const uint8_t* a, size_t rowStride, size_t step, Nv12& out) {
  const int w = f.width, h = f.height;
  const size_t row = static_cast<size_t>(w);
  const int top = alphaTop(h);
  uint8_t* y = out.y.data();
  uint8_t* uv = out.uv.data();
  for (int r = h; r < top; ++r) std::memcpy(y + r * row, y + (h - 1) * row, row);                   // under the fill
  for (int r = h / 2; r < top / 2; ++r) std::memcpy(uv + r * row, uv + (h / 2 - 1) * row, row);
  inBands(h, [&](int first, int last) {
    for (int r = first; r < last; ++r) {
      uint8_t* dst = y + (top + r) * row;
      const uint8_t* src = a + r * rowStride;
      if (step == 1) {
        std::memcpy(dst, src, row);
      } else {
        for (int x = 0; x < w; ++x) dst[x] = src[static_cast<size_t>(x) * step];
      }
    }
  });
  for (int r = h; r < top; ++r) std::memcpy(y + (top + r) * row, y + (top + h - 1) * row, row);     // under the alpha
  std::memset(uv + (top / 2) * row, 128, (top / 2) * row);                                           // neutral colour
}

// The alpha plane alone, width * height, from values `step` bytes apart in rows `rowStride` bytes apart.
void separateAlpha(const VideoFormat& f, const uint8_t* a, size_t rowStride, size_t step, std::vector<uint8_t>& out) {
  const int w = f.width, h = f.height;
  const size_t row = static_cast<size_t>(w);
  out.resize(row * h);
  uint8_t* y = out.data();
  inBands(h, [&](int first, int last) {
    for (int r = first; r < last; ++r) {
      uint8_t* dst = y + r * row;
      const uint8_t* src = a + r * rowStride;
      if (step == 1) {
        std::memcpy(dst, src, row);
      } else {
        for (int x = 0; x < w; ++x) dst[x] = src[static_cast<size_t>(x) * step];
      }
    }
  });
}

// stacked: alpha goes under the fill, so the picture is codedHeight rows; otherwise it is the display height.
void sizeFor(const VideoFormat& f, bool stacked, Nv12& out) {
  const int coded = stacked ? codedHeight(f) : f.height;
  out.width = f.width;
  out.height = coded;
  out.y.resize(static_cast<size_t>(f.width) * coded);
  out.uv.resize(static_cast<size_t>(f.width) * coded / 2);
}

void checkPicture(const VideoFormat& f, const Nv12& in, int rows) {
  const size_t n = static_cast<size_t>(rows);
  if (in.width != f.width || in.height < rows || in.y.size() < n * f.width || in.uv.size() < n * f.width / 2)
    throw std::invalid_argument("the picture does not match the frame header");
}

// The fill, and where the alpha values start: the separate plane when set, else under the fill.
const uint8_t* checkPictures(const VideoFormat& f, const Nv12& in, const uint8_t* alpha) {
  if (f.alpha && alpha) {
    checkPicture(f, in, f.height);
    return alpha;
  }
  checkPicture(f, in, codedHeight(f));
  return f.alpha ? in.y.data() + static_cast<size_t>(alphaTop(f.height)) * f.width : nullptr;
}
}  // namespace

void checkNv12Picture(const VideoFormat& f, const Nv12& in, const uint8_t* alpha) {
  checkSize(f);
  checkPictures(f, in, alpha);
}

// ponytail: one core, a table lookup per byte (about 1 ms for 1080p). Upgrade path: hand over full range.
void copyNv12(const VideoFormat& f, const uint8_t* y, int yStride, const uint8_t* uv, int uvStride, bool fullRange,
              Nv12& out) {
  checkSize(f);
  const int w = f.width, h = f.height;
  out.width = w;
  out.height = h;
  out.fullRange = true;
  out.y.resize(static_cast<size_t>(w) * h);
  out.uv.resize(static_cast<size_t>(w) * h / 2);
  const Table& kLuma = kLumaToFull;
  const Table& kChroma = kChromaToFull;
  auto copy = [&](uint8_t* dst, const uint8_t* src, int stride, int rows, const Table& t) {
    for (int r = 0; r < rows; ++r) {
      const uint8_t* s = src + static_cast<size_t>(r) * stride;
      uint8_t* d = dst + static_cast<size_t>(r) * w;
      if (fullRange) {
        std::memcpy(d, s, w);
      } else {
        for (int x = 0; x < w; ++x) d[x] = t[s[x]];
      }
    }
  };
  copy(out.y.data(), y, yStride, h, kLuma);
  copy(out.uv.data(), uv, uvStride, h / 2, kChroma);
}

VideoFormat previewFormat(const VideoFormat& f) {
  VideoFormat p = f;
  p.alpha = false;
  p.width = std::min(f.width, 640) & ~1;
  p.height = std::max(2, static_cast<int>(std::lround(static_cast<double>(f.height) * p.width / f.width)) & ~1);
  return p;
}

Shrinker::~Shrinker() { sws_freeContext(sws_); }

void Shrinker::shrink(const Nv12& in, int w, int h, int ow, int oh, Nv12& out) {
  out.width = ow;
  out.height = oh;
  if (w == ow && h == oh) {  // a source no wider than a preview: its fill rows as they are
    out.y.assign(in.y.begin(), in.y.begin() + static_cast<ptrdiff_t>(ow) * oh);
    out.uv.assign(in.uv.begin(), in.uv.begin() + static_cast<ptrdiff_t>(ow) * oh / 2);
    return;
  }
  const int size[4] = {w, h, ow, oh};
  if (!sws_ || !std::equal(size, size + 4, size_)) {
    sws_freeContext(sws_);
    sws_ = sws_getContext(w, h, AV_PIX_FMT_NV12, ow, oh, AV_PIX_FMT_NV12, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws_) throw std::runtime_error("cannot create the preview scaler");
    const int* bt709 = sws_getCoefficients(SWS_CS_ITU709);
    sws_setColorspaceDetails(sws_, bt709, 1, bt709, 1, 0, 1 << 16, 1 << 16);  // full range in and out: no change
    std::copy(size, size + 4, size_);
  }
  out.y.resize(static_cast<size_t>(ow) * oh);
  out.uv.resize(static_cast<size_t>(ow) * oh / 2);
  const uint8_t* src[2] = {in.y.data(), in.uv.data()};
  const int srcStride[2] = {in.width, in.width};
  uint8_t* dst[2] = {out.y.data(), out.uv.data()};
  const int dstStride[2] = {ow, ow};
  sws_scale(sws_, src, srcStride, 0, h, dst, dstStride);
}

Packer::~Packer() {
  sws_freeContext(toNv12_);
  sws_freeContext(toBgra_);
}

// Builds only the converter this call needs, and only again when its size changes. A sender never unpacks and
// a receiver never packs, so the other direction's threads are never started.
void Packer::ensure(bool toNv12, int w, int h, bool fullRange) {
  SwsContext*& c = toNv12 ? toNv12_ : toBgra_;
  int* size = toNv12 ? nv12Size_ : bgraSize_;
  if (c && w == size[0] && h == size[1] && (toNv12 || fullRange == bgraFullRange_)) return;
  sws_freeContext(c);
  c = nullptr;  // a throw below leaves no context behind, so the next call tries again
  size[0] = size[1] = 0;
  c = toNv12 ? makeConverter(w, h, AV_PIX_FMT_BGRA, AV_PIX_FMT_NV12, true)
             : makeConverter(w, h, AV_PIX_FMT_NV12, AV_PIX_FMT_BGRA, fullRange);
  bgraFullRange_ = fullRange;
  size[0] = w;
  size[1] = h;
}

// ponytail: colour conversion and premultiplying run on the CPU, a few ms per 1080p frame.
// Upgrade path: hand the encoder a D3D11 texture and do both in a shader.
void Packer::pack(const VideoFormat& f, std::span<const uint8_t> bgra, bool premultiplied, Nv12& out,
                  std::vector<uint8_t>* alphaOut) {
  checkSize(f);
  const int w = f.width, h = f.height;
  if (bgra.size() != static_cast<size_t>(w) * h * 4)
    throw std::invalid_argument("bgra must be width * height * 4 bytes");
  ensure(true, w, h);
  sizeFor(f, !alphaOut, out);

  const uint8_t* src = bgra.data();
  if (f.alpha && !premultiplied) {
    scratch_.resize(bgra.size());
    const uint8_t* in = bgra.data();
    uint8_t* dst = scratch_.data();
    // Bands of rows on the thread pool: a fade makes every pixel need the multiply, which one core
    // cannot do for 1080p inside a 60 fps frame.
    const size_t rowBytes = static_cast<size_t>(w) * 4;
    inBands(h, [=](int first, int last) {
      const size_t end = rowBytes * last;
      for (size_t i = rowBytes * first; i < end; i += 4) {
        const unsigned a = in[i + 3];
        if (a == 255) {  // most pixels of a key are opaque or fully transparent: no multiply
          std::memcpy(dst + i, in + i, 4);
        } else if (a == 0) {
          std::memset(dst + i, 0, 4);
        } else {
          dst[i] = scale(in[i], a);
          dst[i + 1] = scale(in[i + 1], a);
          dst[i + 2] = scale(in[i + 2], a);
          dst[i + 3] = static_cast<uint8_t>(a);
        }
      }
    });
    src = dst;
  }

  uint8_t* const srcPlanes[2] = {const_cast<uint8_t*>(src), nullptr};
  const int srcStride[2] = {w * 4, 0};
  uint8_t* const dstPlanes[2] = {out.y.data(), out.uv.data()};
  const int dstStride[2] = {w, w};
  convert(toNv12_, w, h, AV_PIX_FMT_BGRA, srcPlanes, srcStride, AV_PIX_FMT_NV12, dstPlanes, dstStride, true);
  if (f.alpha && alphaOut) {
    separateAlpha(f, src + 3, static_cast<size_t>(w) * 4, 4, *alphaOut);
  } else if (f.alpha) {
    stackAlpha(f, src + 3, static_cast<size_t>(w) * 4, 4, out);
  }
}

void Packer::unpack(const VideoFormat& f, const Nv12& in, std::vector<uint8_t>& bgra, const uint8_t* alpha) {
  checkSize(f);
  const int w = f.width, h = f.height;
  const uint8_t* a = checkPictures(f, in, alpha);
  ensure(false, w, h, in.fullRange);
  bgra.resize(static_cast<size_t>(w) * h * 4);
  uint8_t* const srcPlanes[2] = {const_cast<uint8_t*>(in.y.data()), const_cast<uint8_t*>(in.uv.data())};
  const int srcStride[2] = {w, w};
  uint8_t* const dstPlanes[2] = {bgra.data(), nullptr};
  const int dstStride[2] = {w * 4, 0};
  convert(toBgra_, w, h, AV_PIX_FMT_NV12, srcPlanes, srcStride, AV_PIX_FMT_BGRA, dstPlanes, dstStride, in.fullRange);
  if (!f.alpha) return;  // the converter wrote alpha 255
  for (size_t i = 0, n = static_cast<size_t>(w) * h; i < n; ++i) bgra[i * 4 + 3] = a[i];
}

// No colour matrix: a table per value, and bands of row pairs on the thread pool (straight alpha measured 7.3 ms
// for 1080p on one core with a divide per sample).
void packUyvy(const VideoFormat& f, const uint8_t* uyvy, int stride, const uint8_t* alpha, int alphaStride,
              bool premultiplied, Nv12& out, std::vector<uint8_t>* alphaOut) {
  checkSize(f);
  const int w = f.width, h = f.height;
  if (!uyvy || stride < w * 2 || (f.alpha && (!alpha || alphaStride < w)))
    throw std::invalid_argument("uyvy needs a stride of at least width * 2, and alpha a plane of at least width");
  sizeFor(f, !alphaOut, out);
  out.fullRange = true;
  const bool multiply = f.alpha && !premultiplied;
  // Row pair r: luma rows 2r and 2r + 1, and chroma row r, the mean of the two input rows' chroma (4:2:2 to
  // 4:2:0), each premultiplied by the mean alpha of the two pixels it covers.
  inBands(h / 2, [&](int first, int last) {
    for (int r = first; r < last; ++r) {
      const uint8_t* s0 = uyvy + static_cast<size_t>(2 * r) * stride;
      const uint8_t* s1 = s0 + stride;
      const uint8_t* a0 = multiply ? alpha + static_cast<size_t>(2 * r) * alphaStride : nullptr;
      const uint8_t* a1 = multiply ? a0 + alphaStride : nullptr;
      uint8_t* y0 = out.y.data() + static_cast<size_t>(2 * r) * w;
      uint8_t* y1 = y0 + w;
      uint8_t* uv = out.uv.data() + static_cast<size_t>(r) * w;
      for (int i = 0; i < w; ++i) {  // i walks the pixels for luma, and U, V, U, V for chroma: both at byte 2 * i
        const uint8_t l0 = kLumaToFull[s0[2 * i + 1]], l1 = kLumaToFull[s1[2 * i + 1]];
        int c0 = kChromaToFull[s0[2 * i]], c1 = kChromaToFull[s1[2 * i]];
        if (multiply) {
          y0[i] = scale(l0, a0[i]);
          y1[i] = scale(l1, a1[i]);
          const int x = i & ~1;  // the first of the two pixels this chroma pair covers
          c0 = scaleChroma(c0, (a0[x] + a0[x + 1] + 1) / 2);
          c1 = scaleChroma(c1, (a1[x] + a1[x + 1] + 1) / 2);
        } else {
          y0[i] = l0;
          y1[i] = l1;
        }
        uv[i] = static_cast<uint8_t>((c0 + c1 + 1) / 2);
      }
    }
  });
  if (f.alpha && alphaOut) {
    separateAlpha(f, alpha, static_cast<size_t>(alphaStride), 1, *alphaOut);
  } else if (f.alpha) {
    stackAlpha(f, alpha, static_cast<size_t>(alphaStride), 1, out);
  }
}

void unpackUyvy(const VideoFormat& f, const Nv12& in, std::vector<uint8_t>& uyva, const uint8_t* alpha) {
  checkSize(f);
  const uint8_t* a = checkPictures(f, in, alpha);
  const int w = f.width, h = f.height;
  const size_t plane = static_cast<size_t>(w) * 2 * h;
  uyva.resize(plane + (f.alpha ? static_cast<size_t>(w) * h : 0));
  inBands(h, [&](int first, int last) {
    for (int r = first; r < last; ++r) {
      const uint8_t* y = in.y.data() + static_cast<size_t>(r) * w;
      const uint8_t* uv = in.uv.data() + static_cast<size_t>(r / 2) * w;  // 4:2:0 to 4:2:2: chroma rows repeat
      uint8_t* d = uyva.data() + static_cast<size_t>(r) * w * 2;
      for (int i = 0; i < w; ++i) {
        d[2 * i] = kChromaToLimited[uv[i]];
        d[2 * i + 1] = kLumaToLimited[y[i]];
      }
    }
  });
  if (f.alpha) std::memcpy(uyva.data() + plane, a, static_cast<size_t>(w) * h);
}

}  // namespace omthx
