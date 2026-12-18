#include <doctest/doctest.h>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "codec.h"
#include "pattern.h"

using namespace omthx;

namespace {
// Null, with a visible message, on a PC that has no hardware encoder for this codec.
std::unique_ptr<Encoder> openEncoder(Codec codec, const VideoFormat& f, bool fullRange = true) {
  try {
    return std::make_unique<Encoder>(codec, f.width, codedHeight(f), f.fpsN, f.fpsD,
                                     targetBitrate(f, Quality::Medium, codec), nullptr, fullRange);
  } catch (const std::runtime_error& e) {
    MESSAGE("SKIPPED, no hardware " << codecName(codec) << " encoder on this PC: " << e.what());
    return nullptr;
  }
}

// Left half luma `left`, right half `right`, neutral chroma: a phone's limited-range black and white.
Nv12 flatPicture(int w, int h, uint8_t left, uint8_t right) {
  Nv12 p;
  p.width = w;
  p.height = h;
  p.y.assign(static_cast<size_t>(w) * h, left);
  for (int r = 0; r < h; ++r)
    std::fill(p.y.begin() + static_cast<ptrdiff_t>(r) * w + w / 2, p.y.begin() + static_cast<ptrdiff_t>(r + 1) * w,
              right);
  p.uv.assign(static_cast<size_t>(w) * h / 2, 128);
  return p;
}

// The green channel, well inside one half and away from the boundary: neutral chroma, so B, G and R agree.
int bgraGrey(const std::vector<uint8_t>& bgra, int w, int h, bool right) {
  int worst = right ? 255 : 0;
  const int x0 = right ? w / 2 + 20 : 20;
  const int x1 = right ? w - 20 : w / 2 - 20;
  for (int r = 20; r < h - 20; r += 7)
    for (int x = x0; x < x1; x += 7) {
      const int v = bgra[(static_cast<size_t>(r) * w + x) * 4 + 1];
      worst = right ? std::min(worst, v) : std::max(worst, v);
    }
  return worst;
}

std::vector<Packet> encodePattern(Encoder& enc, const VideoFormat& f, int frames, int keyAt) {
  Packer packer;
  Nv12 pic;
  std::vector<uint8_t> bgra;
  std::vector<Packet> all;
  for (int i = 0; i < frames; ++i) {
    drawPattern(bgra, f.width, f.height, i, f.alpha);
    packer.pack(f, bgra, false, pic);
    for (Packet& p : enc.encode(pic, i == keyAt)) all.push_back(std::move(p));
  }
  return all;
}

// The NAL types a keyframe must carry so a late joiner can start from it.
std::vector<int> parameterSets(Codec codec) {
  return codec == Codec::H264 ? std::vector<int>{7, 8} : std::vector<int>{32, 33, 34};  // SPS, PPS; VPS, SPS, PPS
}

bool startsWith(const std::string& text, const char* prefix) { return text.rfind(prefix, 0) == 0; }
}  // namespace

TEST_CASE("Encoder::order lists the encoders of the chosen codec, NVIDIA first and software last") {
  CHECK(Encoder::order(Codec::Hevc) ==
        std::vector<std::string>{"hevc_nvenc", "hevc_amf", "hevc_qsv", "hevc_mf", "libx265"});
  CHECK(Encoder::order(Codec::H264) ==
        std::vector<std::string>{"h264_nvenc", "h264_amf", "h264_qsv", "h264_mf", "libx264"});
}

TEST_CASE("Encoder: a picture no hardware takes throws and names every encoder of that codec") {
  Codec codec = Codec::Hevc;
  SUBCASE("hevc") { codec = Codec::Hevc; }
  SUBCASE("h264") { codec = Codec::H264; }
  std::string what;
  try {
    Encoder enc(codec, 16384, 16384, 60, 1, 1'000'000);  // larger than any level of either codec
  } catch (const std::runtime_error& e) {
    what = e.what();
  }
  REQUIRE_FALSE(what.empty());
  for (const std::string& name : Encoder::order(codec)) CHECK(what.find(name) != std::string::npos);
  const Codec other = codec == Codec::Hevc ? Codec::H264 : Codec::Hevc;
  for (const std::string& name : Encoder::order(other)) CHECK(what.find(name) == std::string::npos);  // no fallback
}

TEST_CASE("Encoder: first packet is a self-contained keyframe, then no keyframes until one is forced") {
  Codec codec = Codec::Hevc;
  SUBCASE("hevc") { codec = Codec::Hevc; }
  SUBCASE("h264") { codec = Codec::H264; }
  const VideoFormat f{1280, 720, 60, 1, false};
  auto enc = openEncoder(codec, f);
  if (!enc) return;
  MESSAGE("encoder: " << enc->name());
  CHECK(enc->codec() == codec);
  CHECK(startsWith(enc->name(), codecName(codec)));
  const std::vector<Packet> all = encodePattern(*enc, f, 30, 20);
  REQUIRE(all.size() >= 29);  // low delay: the encoder holds back one picture at most
  CHECK(all[0].keyframe);
  for (int type : parameterSets(codec)) CHECK(hasNalType(codec, all[0].data, type));
  for (size_t i = 1; i < 20; ++i) CHECK_FALSE(all[i].keyframe);
  CHECK(all[20].keyframe);
  for (int type : parameterSets(codec)) CHECK(hasNalType(codec, all[20].data, type));  // a late joiner can start here
}

TEST_CASE("a picture with alpha survives pack, encode, decode and unpack") {
  Codec codec = Codec::Hevc;
  SUBCASE("hevc") { codec = Codec::Hevc; }
  SUBCASE("h264") { codec = Codec::H264; }
  const VideoFormat f{1280, 720, 60, 1, true};
  auto enc = openEncoder(codec, f);
  if (!enc) return;
  Decoder dec(codec);
  Packer packer;
  Nv12 pic, decoded;
  std::vector<uint8_t> src, back;
  drawPattern(src, f.width, f.height, 0, true);  // a still picture, so any decoded frame can be compared with it
  int pictures = 0;
  for (int i = 0; i < 30; ++i) {
    packer.pack(f, src, false, pic);
    for (const Packet& p : enc->encode(pic, false)) {
      int64_t ts = 0;
      if (dec.decode(p.data, i, decoded, ts) != Decoded::Picture) continue;
      packer.unpack(f, decoded, back);
      ++pictures;
    }
  }
  MESSAGE("decoder: " << dec.name());
  CHECK(dec.codec() == codec);
  CHECK(startsWith(dec.name(), codecName(codec)));
  REQUIRE(pictures >= 20);
  REQUIRE(back.size() == src.size());
  double alphaError = 0, colourError = 0;
  const size_t pixels = static_cast<size_t>(f.width) * f.height;
  for (size_t i = 0; i < pixels; ++i) {
    const int a = src[i * 4 + 3];
    alphaError += std::abs(back[i * 4 + 3] - a);
    for (int k = 0; k < 3; ++k) colourError += std::abs(back[i * 4 + k] - (src[i * 4 + k] * a + 127) / 255);
  }
  alphaError /= pixels;
  colourError /= pixels * 3.0;
  MESSAGE("mean alpha error " << alphaError << ", mean colour error " << colourError << " (0 to 255)");
  CHECK(alphaError < 3.0);
  CHECK(colourError < 6.0);
}

TEST_CASE("VMX alpha: one grey plane, coded on the CPU, comes back close and small") {
  const int w = 1920, h = 1080;
  std::vector<uint8_t> bgra, plane(static_cast<size_t>(w) * h), back, coded;
  drawPattern(bgra, w, h, 0, true);
  for (size_t i = 0; i < plane.size(); ++i) plane[i] = bgra[i * 4 + 3];
  AlphaDecoder dec;
  for (Quality q : {Quality::Low, Quality::Medium, Quality::High}) {
    AlphaEncoder enc(w, h, q);
    enc.encode(plane.data(), w, coded);
    REQUIRE(dec.decode(coded, w, h, back));
    REQUIRE(back.size() == plane.size());
    double err = 0;
    for (size_t i = 0; i < plane.size(); ++i) err += std::abs(back[i] - plane[i]);
    MESSAGE("VMX quality " << AlphaEncoder::vmxQuality(q) << ": " << coded.size() << " bytes, mean error "
                           << err / plane.size());
    CHECK(err / plane.size() < 1.5);
    CHECK(coded.size() < 64u * 1024);  // a few Mbps at 60 fps
  }
  CHECK_FALSE(dec.decode(std::vector<uint8_t>(100, 0x5A), w, h, back));  // garbage is refused, not a crash
  CHECK_THROWS_AS(AlphaEncoder(8, 8, Quality::Medium), std::runtime_error);  // smaller than VMX takes
}

TEST_CASE("a picture with alpha survives as the fill on the GPU and alpha by VMX") {
  Codec codec = Codec::Hevc;
  SUBCASE("hevc") { codec = Codec::Hevc; }
  SUBCASE("h264") { codec = Codec::H264; }
  const VideoFormat f{1280, 720, 60, 1, true};
  std::unique_ptr<Encoder> enc;
  try {
    enc = std::make_unique<Encoder>(codec, f.width, f.height, f.fpsN, f.fpsD, fillBitrate(f, Quality::Medium, codec));
  } catch (const std::runtime_error& e) {
    MESSAGE("SKIPPED, no hardware " << codecName(codec) << " encoder on this PC: " << e.what());
    return;
  }
  AlphaEncoder alphaEnc(f.width, f.height, Quality::Medium);
  AlphaDecoder alphaDec;
  Decoder dec(codec);
  Packer packer;
  Nv12 fill, decoded;
  std::vector<uint8_t> src, alpha, coded, alphaBack, back;
  drawPattern(src, f.width, f.height, 0, true);
  int pictures = 0;
  for (int i = 0; i < 30; ++i) {
    packer.pack(f, src, false, fill, &alpha);
    REQUIRE(fill.height == 720);
    alphaEnc.encode(alpha.data(), f.width, coded);
    REQUIRE(alphaDec.decode(coded, f.width, f.height, alphaBack));
    for (const Packet& p : enc->encode(fill, i == 0)) {
      int64_t ts = 0;
      if (dec.decode(p.data, i, decoded, ts) != Decoded::Picture) continue;
      packer.unpack(f, decoded, back, alphaBack.data());  // a still picture: any frame's alpha is this one's
      ++pictures;
    }
  }
  REQUIRE(pictures >= 20);
  REQUIRE(back.size() == src.size());
  double alphaError = 0, colourError = 0;
  const size_t pixels = static_cast<size_t>(f.width) * f.height;
  for (size_t i = 0; i < pixels; ++i) {
    const int a = src[i * 4 + 3];
    alphaError += std::abs(back[i * 4 + 3] - a);
    for (int k = 0; k < 3; ++k) colourError += std::abs(back[i * 4 + k] - (src[i * 4 + k] * a + 127) / 255);
  }
  alphaError /= pixels;
  colourError /= pixels * 3.0;
  MESSAGE("mean alpha error " << alphaError << ", mean colour error " << colourError << " (0 to 255)");
  CHECK(alphaError < 3.0);
  CHECK(colourError < 6.0);
}

TEST_CASE("a limited-range HX stream decodes to full-range Bgra on the CPU") {
  Codec codec = Codec::Hevc;
  SUBCASE("hevc") { codec = Codec::Hevc; }
  SUBCASE("h264") { codec = Codec::H264; }
  const VideoFormat f{640, 360, 60, 1, false};
  auto enc = openEncoder(codec, f, false);  // the phone's stream: limited range, flagged as such
  if (!enc) return;
  const Nv12 pic = flatPicture(f.width, f.height, 16, 235);
  Decoder dec(codec, true);  // software: Packer::unpack is the CPU conversion
  Packer packer;
  Nv12 decoded;
  std::vector<uint8_t> bgra;
  bool got = false;
  for (int i = 0; i < 30 && !got; ++i) {
    for (const Packet& p : enc->encode(pic, i == 0)) {
      int64_t ts = 0;
      if (dec.decode(p.data, i, decoded, ts) != Decoded::Picture) continue;
      CHECK_FALSE(decoded.fullRange);
      packer.unpack(f, decoded, bgra);
      got = true;
      break;
    }
  }
  REQUIRE(got);
  MESSAGE("black " << bgraGrey(bgra, f.width, f.height, false) << ", white "
                   << bgraGrey(bgra, f.width, f.height, true));
  CHECK(bgraGrey(bgra, f.width, f.height, false) <= 3);
  CHECK(bgraGrey(bgra, f.width, f.height, true) >= 252);
}

TEST_CASE("a full-range HX stream keeps its values in Bgra") {
  Codec codec = Codec::Hevc;
  SUBCASE("hevc") { codec = Codec::Hevc; }
  SUBCASE("h264") { codec = Codec::H264; }
  const VideoFormat f{640, 360, 60, 1, false};
  auto enc = openEncoder(codec, f);  // our own sender's stream: full range
  if (!enc) return;
  const Nv12 pic = flatPicture(f.width, f.height, 16, 235);
  Decoder dec(codec, true);
  Packer packer;
  Nv12 decoded;
  std::vector<uint8_t> bgra;
  bool got = false;
  for (int i = 0; i < 30 && !got; ++i) {
    for (const Packet& p : enc->encode(pic, i == 0)) {
      int64_t ts = 0;
      if (dec.decode(p.data, i, decoded, ts) != Decoded::Picture) continue;
      CHECK(decoded.fullRange);
      packer.unpack(f, decoded, bgra);
      got = true;
      break;
    }
  }
  REQUIRE(got);
  MESSAGE("black " << bgraGrey(bgra, f.width, f.height, false) << ", white "
                   << bgraGrey(bgra, f.width, f.height, true));
  CHECK(bgraGrey(bgra, f.width, f.height, false) >= 13);
  CHECK(bgraGrey(bgra, f.width, f.height, false) <= 19);
  CHECK(bgraGrey(bgra, f.width, f.height, true) >= 232);
  CHECK(bgraGrey(bgra, f.width, f.height, true) <= 238);
}

TEST_CASE("Decoder: garbage is an error, not a crash, and a keyframe decodes afterwards") {
  Codec codec = Codec::Hevc;
  SUBCASE("hevc") { codec = Codec::Hevc; }
  SUBCASE("h264") { codec = Codec::H264; }
  const VideoFormat f{1280, 720, 60, 1, false};
  auto enc = openEncoder(codec, f);
  if (!enc) return;
  // 24, not 12: a software encoder's lookahead and the software decoder's three frames of delay both hold pictures.
  const std::vector<Packet> all = encodePattern(*enc, f, 24, -1);
  Decoder dec(codec);
  Nv12 out;
  int64_t ts = 0;
  const std::vector<uint8_t> junk(500, 0x5A);
  CHECK(dec.decode(junk, 0, out, ts) != Decoded::Picture);
  CHECK(dec.decode({}, 0, out, ts) == Decoded::Error);
  bool picture = false;
  for (size_t i = 0; i < all.size(); ++i) {
    if (dec.decode(all[i].data, static_cast<int64_t>(i), out, ts) == Decoded::Picture) picture = true;
  }
  CHECK(picture);
  CHECK(out.width == 1280);
  CHECK(out.height == 720);
}

namespace {
// Black, white, grey and red vertical bars, 16 pixels each, in limited-range BT.709 UYVY. The space between rows is
// filled with a byte no bar uses: a converter that reads it shows up in the comparison.
std::vector<uint8_t> uyvyBars(int width, int height, int stride) {
  struct Bar {
    uint8_t y, u, v;
  };
  const Bar bars[4] = {{16, 128, 128}, {235, 128, 128}, {126, 128, 128}, {63, 102, 240}};
  std::vector<uint8_t> p(static_cast<size_t>(stride) * height, 0x5A);
  for (int r = 0; r < height; ++r) {
    uint8_t* row = p.data() + static_cast<size_t>(r) * stride;
    for (int x = 0; x < width; x += 2) {
      const Bar& b = bars[x / (width / 4)];
      row[2 * x] = b.u;
      row[2 * x + 1] = b.y;
      row[2 * x + 2] = b.v;
      row[2 * x + 3] = b.y;
    }
  }
  return p;
}

// Every Y, U and V sample of the GPU picture within 2 of packUyvy's.
void checkSamePicture(const Nv12& gpu, const Nv12& cpu) {
  REQUIRE(gpu.y.size() == cpu.y.size());
  REQUIRE(gpu.uv.size() == cpu.uv.size());
  int worstY = 0, worstUV = 0;
  for (size_t i = 0; i < gpu.y.size(); ++i) worstY = std::max(worstY, std::abs(gpu.y[i] - cpu.y[i]));
  for (size_t i = 0; i < gpu.uv.size(); ++i) worstUV = std::max(worstUV, std::abs(gpu.uv[i] - cpu.uv[i]));
  MESSAGE("worst difference: Y " << worstY << ", UV " << worstUV);
  for (size_t i = 0; i < gpu.y.size(); ++i) CHECK(std::abs(gpu.y[i] - cpu.y[i]) <= 2);
  for (size_t i = 0; i < gpu.uv.size(); ++i) CHECK(std::abs(gpu.uv[i] - cpu.uv[i]) <= 2);
}
}  // namespace

TEST_CASE("UyvyToNv12 matches packUyvy") {
  const int w = 64, h = 16;
  const VideoFormat f{w, h, 60, 1, false};
  const std::vector<uint8_t> uyvy = uyvyBars(w, h, w * 2);
  Nv12 cpu;
  packUyvy(f, uyvy.data(), w * 2, nullptr, 0, false, cpu);
  UyvyToNv12 converter;
  GpuPicture gpu;
  try {
    converter.convert(uyvy.data(), w * 2, w, h, gpu);
  } catch (const std::runtime_error& e) {
    MESSAGE("SKIPPED, no D3D11 device to convert UYVY on this PC: " << e.what());
    return;
  }
  Nv12 got;
  REQUIRE(downloadNv12(gpu.frame, got));
  checkSamePicture(got, cpu);
}

TEST_CASE("UyvyToNv12 reads padded rows") {
  const int w = 64, h = 16, stride = w * 2 + 64;
  const VideoFormat f{w, h, 60, 1, false};
  const std::vector<uint8_t> uyvy = uyvyBars(w, h, stride);
  Nv12 cpu;
  packUyvy(f, uyvy.data(), stride, nullptr, 0, false, cpu);
  UyvyToNv12 converter;
  GpuPicture gpu;
  try {
    converter.convert(uyvy.data(), stride, w, h, gpu);
  } catch (const std::runtime_error& e) {
    MESSAGE("SKIPPED, no D3D11 device to convert UYVY on this PC: " << e.what());
    return;
  }
  Nv12 got;
  REQUIRE(downloadNv12(gpu.frame, got));
  checkSamePicture(got, cpu);
}

namespace {
// Chroma that changes down the rows, which is where the video processor merges 4:2:2 into 4:2:0: the left half
// alternates red and blue every row (a point sample of one row shows), the right half in two-row blocks (a
// half-line vertical shift shows). Luma is flat, so only the merge is under test.
std::vector<uint8_t> uyvyChromaRows(int width, int height) {
  struct Chroma {
    uint8_t u, v;
  };
  const Chroma red{102, 240}, blue{240, 118};
  std::vector<uint8_t> p(static_cast<size_t>(width) * height * 2);
  for (int r = 0; r < height; ++r) {
    uint8_t* row = p.data() + static_cast<size_t>(r) * width * 2;
    for (int x = 0; x < width; x += 2) {
      const bool left = x < width / 2;
      const Chroma& c = (left ? r % 2 == 0 : (r / 2) % 2 == 0) ? red : blue;
      row[2 * x] = c.u;
      row[2 * x + 1] = 126;
      row[2 * x + 2] = c.v;
      row[2 * x + 3] = 126;
    }
  }
  return p;
}
}  // namespace

TEST_CASE("UyvyToNv12 merges chroma rows like packUyvy") {
  const int w = 64, h = 16;
  const VideoFormat f{w, h, 60, 1, false};
  const std::vector<uint8_t> uyvy = uyvyChromaRows(w, h);
  Nv12 cpu;
  packUyvy(f, uyvy.data(), w * 2, nullptr, 0, false, cpu);
  UyvyToNv12 converter;
  GpuPicture gpu;
  try {
    converter.convert(uyvy.data(), w * 2, w, h, gpu);
  } catch (const std::runtime_error& e) {
    MESSAGE("SKIPPED, no D3D11 device to convert UYVY on this PC: " << e.what());
    return;
  }
  Nv12 got;
  REQUIRE(downloadNv12(gpu.frame, got));
  checkSamePicture(got, cpu);
}

TEST_CASE("Decoder: a stream of the other codec never becomes a picture") {
  Codec stream = Codec::Hevc;
  SUBCASE("hevc stream, h264 decoder") { stream = Codec::Hevc; }
  SUBCASE("h264 stream, hevc decoder") { stream = Codec::H264; }
  const VideoFormat f{1280, 720, 60, 1, false};
  auto enc = openEncoder(stream, f);
  if (!enc) return;
  const std::vector<Packet> all = encodePattern(*enc, f, 12, -1);
  Decoder dec(stream == Codec::Hevc ? Codec::H264 : Codec::Hevc);
  Nv12 out;
  int64_t ts = 0;
  for (size_t i = 0; i < all.size(); ++i) {
    CHECK(dec.decode(all[i].data, static_cast<int64_t>(i), out, ts) != Decoded::Picture);
  }
}

TEST_CASE("SEC-01: VMX alpha publishes only the current decoded plane") {
  AlphaDecoder decoder;
  std::vector<uint8_t> output;
  const auto makePlane = [](int w, int h, uint8_t level) {
    AlphaEncoder encoder(w, h, Quality::High);
    const std::vector<uint8_t> pixels(static_cast<size_t>(w) * h, level);
    std::vector<uint8_t> encoded;
    encoder.encode(pixels.data(), w, encoded);
    return encoded;
  };
  const auto checkPlane = [&](const std::vector<uint8_t>& input, int w, int h, int level) {
    REQUIRE(decoder.decode(input, w, h, output));
    REQUIRE(output.size() == static_cast<size_t>(w) * h);
    CHECK(std::all_of(output.begin(), output.end(), [=](uint8_t pixel) {
      return std::abs(static_cast<int>(pixel) - level) <= 4;
    }));
  };
  const auto dark = makePlane(640, 360, 32);
  const auto light = makePlane(360, 640, 208);  // same byte count as the landscape plane
  const auto small = makePlane(320, 180, 96);

  checkPlane(dark, 640, 360, 32);
  CHECK_FALSE(decoder.decode({}, 640, 360, output));  // no new alpha was supplied
  CHECK(output.empty());
  checkPlane(light, 360, 640, 208);
  checkPlane(small, 320, 180, 96);
  checkPlane(dark, 640, 360, 32);
}
