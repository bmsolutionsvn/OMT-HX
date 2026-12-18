#include <doctest/doctest.h>

#include <algorithm>
#include <ostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "codec.h"
#include "readback_wait.h"

using namespace omthx;

TEST_CASE("readback polling respects the call deadline and preserves a pending copy") {
  using namespace std::chrono_literals;
  const ReadbackClock::time_point start{};
  auto now = start;
  int attempts = 0;
  int naps = 0;
  const auto stillDrawing = [&] {
    // A sentinel bounds the test on a regression, even if the wait policy is unbounded.
    return ++attempts < 5 ? ReadbackPoll::Pending : ReadbackPoll::Failed;
  };
  auto clock = [&] { return now; };
  auto nap = [&] { ++naps; now += 1ms; };

  SUBCASE("no wait: ready is delivered, pending returns without sleeping") {
    CHECK(pollReadback(start + 8ms, start, [] { return ReadbackPoll::Ready; }, clock, nap) == ReadbackPoll::Ready);
    CHECK(pollReadback(start + 8ms, start, stillDrawing, clock, nap) == ReadbackPoll::Expired);
    CHECK(attempts == 1);
    CHECK(naps == 0);
  }
  SUBCASE("multiple copies or a draining read have no soft limit") {
    CHECK(pollReadback(ReadbackClock::time_point::max(), start + 2ms, stillDrawing, clock, nap) ==
          ReadbackPoll::Expired);
    CHECK(attempts == 2);
    CHECK(naps == 2);
    CHECK(pollReadback(start + 8ms, start + 6ms, [] { return ReadbackPoll::Ready; }, clock, nap) ==
          ReadbackPoll::Ready);
  }
  SUBCASE("one young copy can stop at the soft limit without failing the GPU") {
    CHECK(pollReadback(start + 2ms, start + 10ms, stillDrawing, clock, nap) == ReadbackPoll::Pending);
    CHECK(naps == 2);
  }
  SUBCASE("a device error does not become a timeout") {
    CHECK(pollReadback(start + 8ms, start + 2ms, [] { return ReadbackPoll::Failed; }, clock, nap) ==
          ReadbackPoll::Failed);
    CHECK(naps == 0);
  }
}


TEST_CASE("targetBitrate follows bits per pixel, quality, alpha and codec") {
  VideoFormat f{1920, 1080, 60, 1, false};
  CHECK(targetBitrate(f, Quality::Low, Codec::Hevc) == 14'929'920);
  CHECK(targetBitrate(f, Quality::Medium, Codec::Hevc) == 29'859'840);
  CHECK(targetBitrate(f, Quality::High, Codec::Hevc) == 49'766'400);
  CHECK(targetBitrate(f, Quality::Low, Codec::H264) == 20'901'888);  // 1.4 times HEVC
  CHECK(targetBitrate(f, Quality::Medium, Codec::H264) == 41'803'776);
  CHECK(targetBitrate(f, Quality::High, Codec::H264) == 69'672'960);
  f.alpha = true;
  CHECK(targetBitrate(f, Quality::Medium, Codec::Hevc) == 37'324'800);
  CHECK(targetBitrate(f, Quality::Medium, Codec::H264) == 52'254'720);
  CHECK(targetBitrate(VideoFormat{1280, 720, 30000, 1001, false}, Quality::Medium, Codec::Hevc) == 6'628'891);
}

TEST_CASE("with VMX alpha the fill gets the opaque bitrate, and VMX takes 16x16 to 8K") {
  const VideoFormat opaque{1920, 1080, 60, 1, false};
  const VideoFormat keyed{1920, 1080, 60, 1, true};
  for (Codec codec : {Codec::Hevc, Codec::H264})
    CHECK(fillBitrate(keyed, Quality::Medium, codec) == targetBitrate(opaque, Quality::Medium, codec));
  CHECK(vmxAlphaFits(keyed));
  CHECK(vmxAlphaFits(VideoFormat{7680, 4320, 60, 1, true}));
  CHECK(vmxAlphaFits(VideoFormat{16, 16, 60, 1, true}));
  CHECK_FALSE(vmxAlphaFits(VideoFormat{14, 16, 60, 1, true}));
  CHECK_FALSE(vmxAlphaFits(VideoFormat{16, 8, 60, 1, true}));
  CHECK_FALSE(vmxAlphaFits(VideoFormat{8192, 4320, 60, 1, true}));
}

TEST_CASE("codec tags are the FourCCs HEVC and H264 and nothing else is a codec") {
  CHECK(codecTag(Codec::Hevc) == 0x43564548);
  CHECK(codecTag(Codec::H264) == 0x34363248);
  Codec c = Codec::Hevc;
  CHECK(codecFromTag(0x34363248, c));
  CHECK(c == Codec::H264);
  CHECK(codecFromTag(0x43564548, c));
  CHECK(c == Codec::Hevc);
  c = Codec::H264;
  CHECK_FALSE(codecFromTag(0x31584D56, c));  // VMX1
  CHECK_FALSE(codecFromTag(0, c));
  CHECK(c == Codec::H264);  // untouched by a tag that is not a codec
  CHECK(std::string(codecName(Codec::Hevc)) == "hevc");
  CHECK(std::string(codecName(Codec::H264)) == "h264");
}

TEST_CASE("isKeyframe and hasNalType read HEVC NAL unit types from Annex B data") {
  const std::vector<uint8_t> idr{0, 0, 0, 1, 0x40, 1, 0xAA, 0, 0, 1, 0x26, 1, 0xBB};  // VPS (32), then IDR (19)
  const std::vector<uint8_t> trail{0, 0, 0, 1, 0x02, 1, 0xCC};                         // TRAIL_R (1)
  const std::vector<uint8_t> cra{0, 0, 1, 0x2A, 1};                                    // CRA (21)
  const std::vector<uint8_t> cut{0, 0, 1};                                             // start code, nothing after
  CHECK(isKeyframe(Codec::Hevc, idr));
  CHECK(isKeyframe(Codec::Hevc, cra));
  CHECK_FALSE(isKeyframe(Codec::Hevc, trail));
  CHECK_FALSE(isKeyframe(Codec::Hevc, cut));
  CHECK_FALSE(isKeyframe(Codec::Hevc, std::vector<uint8_t>{}));
  CHECK(hasNalType(Codec::Hevc, idr, 32));
  CHECK(hasNalType(Codec::Hevc, idr, 19));
  CHECK_FALSE(hasNalType(Codec::Hevc, trail, 32));
}

TEST_CASE("isKeyframe and hasNalType read H.264 NAL unit types from Annex B data") {
  // What an AMD keyframe looks like: AUD (9), SPS (7), PPS (8), then the IDR (5) last.
  const std::vector<uint8_t> idr{0, 0, 0, 1, 0x09, 0x10, 0, 0, 0, 1, 0x67, 0xAA,
                                 0, 0, 1,    0x68, 0xBB, 0, 0, 1, 0x65, 0xCC};
  const std::vector<uint8_t> slice{0, 0, 0, 1, 0x09, 0x30, 0, 0, 1, 0x41, 0xDD};  // AUD, then a non-IDR slice (1)
  const std::vector<uint8_t> cut{0, 0, 1};
  CHECK(isKeyframe(Codec::H264, idr));
  CHECK_FALSE(isKeyframe(Codec::H264, slice));
  CHECK_FALSE(isKeyframe(Codec::H264, cut));
  CHECK_FALSE(isKeyframe(Codec::H264, std::vector<uint8_t>{}));
  CHECK(hasNalType(Codec::H264, idr, 7));
  CHECK(hasNalType(Codec::H264, idr, 8));
  CHECK(hasNalType(Codec::H264, idr, 5));
  CHECK_FALSE(hasNalType(Codec::H264, slice, 7));
}

TEST_CASE("a keyframe of one codec is not a keyframe when read as the other") {
  const std::vector<uint8_t> hevcIdr{0, 0, 0, 1, 0x26, 1, 0xBB};  // HEVC IDR (19); read as H.264 the byte is type 6
  const std::vector<uint8_t> h264Idr{0, 0, 0, 1, 0x65, 0xCC};     // H.264 IDR (5); read as HEVC the byte is type 50
  CHECK_FALSE(isKeyframe(Codec::H264, hevcIdr));
  CHECK_FALSE(isKeyframe(Codec::Hevc, h264Idr));
}

TEST_CASE("alphaTop rounds up to 16 and codedHeight doubles it only with alpha") {
  CHECK(alphaTop(1080) == 1088);
  CHECK(alphaTop(720) == 720);
  CHECK(alphaTop(1) == 16);
  CHECK(codedHeight(VideoFormat{1920, 1080, 60, 1, true}) == 2176);
  CHECK(codedHeight(VideoFormat{1920, 1080, 60, 1, false}) == 1080);
}

TEST_CASE("previewFormat is 640 wide at most, keeps the shape and rate, has even sizes and no alpha") {
  CHECK(previewFormat(VideoFormat{1920, 1080, 50, 1, true}) == VideoFormat{640, 360, 50, 1, false});
  CHECK(previewFormat(VideoFormat{3840, 2160, 60, 1, false}) == VideoFormat{640, 360, 60, 1, false});
  CHECK(previewFormat(VideoFormat{1080, 1920, 30, 1, false}) == VideoFormat{640, 1138, 30, 1, false});
  CHECK(previewFormat(VideoFormat{321, 241, 60, 1, false}) == VideoFormat{320, 240, 60, 1, false});
}

TEST_CASE("a preview stream's frames say so in their metadata, and keep their number") {
  const std::string m = seqMetadata(7, {}, true);
  uint64_t seq = 0;
  CHECK(isPreviewStream(m));
  CHECK(parseSeq(m, seq));
  CHECK(seq == 7);
  CHECK_FALSE(isPreviewStream(seqMetadata(7)));
  CHECK_FALSE(isPreviewStream(seqMetadata(7, AlphaPart{100, false})));
  CHECK_FALSE(isPreviewStream(""));
}

TEST_CASE("Shrinker scales the fill rows of a picture down") {
  Nv12 in{64, 64, std::vector<uint8_t>(64 * 64, 200), std::vector<uint8_t>(64 * 32, 90)};
  std::fill(in.y.begin() + 32 * 64, in.y.end(), 10);  // rows below the fill, as in a stacked picture
  Nv12 out;
  Shrinker s;
  s.shrink(in, 64, 32, 16, 8, out);
  CHECK(out.width == 16);
  CHECK(out.height == 8);
  CHECK(out.y.size() == 16u * 8);
  CHECK(out.uv.size() == 16u * 4);
  CHECK(std::all_of(out.y.begin(), out.y.end(), [](uint8_t v) { return v > 195 && v < 205; }));
  CHECK(std::all_of(out.uv.begin(), out.uv.end(), [](uint8_t v) { return v > 85 && v < 95; }));
  s.shrink(in, 64, 32, 64, 32, out);  // the same size: the fill rows copied
  CHECK(out.y == std::vector<uint8_t>(64 * 32, 200));
  CHECK(out.uv == std::vector<uint8_t>(64 * 16, 90));
}

TEST_CASE("isGap flags a timestamp step of more than one and a half frames, or backwards") {
  CHECK_FALSE(isGap(0, 166'667, 60, 1));
  CHECK_FALSE(isGap(1'000'000, 1'166'666, 60, 1));
  CHECK(isGap(0, 333'334, 60, 1));   // one frame missing
  CHECK(isGap(500, 500, 60, 1));     // no progress
  CHECK(isGap(500, 100, 60, 1));     // the source restarted
  CHECK_FALSE(isGap(0, 333'667, 30000, 1001));
  CHECK_FALSE(isGap(0, 5, 0, 1));    // unknown frame rate: never a gap
}

TEST_CASE("frame numbers round-trip through the per-frame metadata") {
  uint64_t n = 0;
  CHECK(parseSeq(seqMetadata(0), n));
  CHECK(n == 0);
  CHECK(parseSeq(seqMetadata(18'446'744'073'709'551'615ULL), n));
  CHECK(n == 18'446'744'073'709'551'615ULL);
  CHECK(parseSeq("<other /><OMTHX Seq=\"42\" />", n));
  CHECK(n == 42);
  CHECK_FALSE(parseSeq("", n));
  CHECK_FALSE(parseSeq("<OMTHX Keyframe=\"true\" />", n));
  CHECK_FALSE(parseSeq("<OMTHX Seq=\"\" />", n));
  CHECK_FALSE(parseSeq("<OMTHX Seq=\"12", n));  // cut short
}

TEST_CASE("VMX alpha, or that the frame repeats the last one, rides in the same metadata") {
  CHECK(seqMetadata(7) == "<OMTHX Seq=\"7\" />");  // what a source without VMX alpha sends
  CHECK(seqMetadata(7, AlphaPart{1234, false}) == "<OMTHX Seq=\"7\" Alpha=\"1234\" />");
  CHECK(seqMetadata(7, AlphaPart{0, true}) == "<OMTHX Seq=\"7\" Alpha=\"same\" />");
  uint64_t n = 0;
  CHECK(parseSeq(seqMetadata(7, AlphaPart{1234, false}), n));
  CHECK(n == 7);
  CHECK(parseSeq(seqMetadata(8, AlphaPart{0, true}), n));
  CHECK(n == 8);
  AlphaPart a = parseAlpha(seqMetadata(7, AlphaPart{1234, false}));
  CHECK(a.bytes == 1234);
  CHECK_FALSE(a.repeats);
  a = parseAlpha(seqMetadata(7, AlphaPart{0, true}));
  CHECK(a.bytes == 0);
  CHECK(a.repeats);
  CHECK(a.any());
  CHECK_FALSE(parseAlpha(seqMetadata(7)).any());
  CHECK_FALSE(parseAlpha("").any());
  CHECK_FALSE(parseAlpha("<OMTHX Seq=\"7\" Alpha=\"\" />").any());
  CHECK_FALSE(parseAlpha("<OMTHX Seq=\"7\" Alpha=\"12").any());                 // cut short
  CHECK_FALSE(parseAlpha("<OMTHX Seq=\"7\" Alpha=\"sam").any());
  CHECK_FALSE(parseAlpha("<OMTHX Seq=\"7\" /><Other Alpha=\"5\" />").any());  // not the OMTHX element's
}

TEST_CASE("the sender's encoder rides in the metadata for a receiver to show") {
  CHECK(seqMetadata(7, {}, false, "hevc_amf (d3d11)") ==
        "<OMTHX Seq=\"7\" Enc=\"hevc_amf (d3d11)\" />");
  CHECK(seqMetadata(7, AlphaPart{0, true}, true, "hevc_nvenc") ==
        "<OMTHX Seq=\"7\" Alpha=\"same\" Preview=\"true\" Enc=\"hevc_nvenc\" />");
  CHECK(parseEncoder(seqMetadata(7, {}, false, "hevc_amf (d3d11)")) == "hevc_amf (d3d11)");
  CHECK(parseEncoder(seqMetadata(7)).empty());  // an older source does not say
  CHECK(parseEncoder("").empty());
  CHECK(parseEncoder("<OMTHX Seq=\"7\" Enc=\"hevc_amf").empty());             // cut short
  CHECK(parseEncoder("<OMTHX Seq=\"7\" /><Other Enc=\"x\" />").empty());      // not the OMTHX element's
}

TEST_CASE("keyframe requests say which stream and why, and old ones mean both streams") {
  KeyframeAsk ask;
  for (bool preview : {false, true}) {
    for (bool join : {false, true}) {
      const std::string request = keyframeRequest(preview, join);
      CHECK(request.starts_with("<OMTHX Keyframe"));
      REQUIRE(parseKeyframeRequest(request, ask));
      CHECK(ask.full == !preview);
      CHECK(ask.preview == preview);
      CHECK(ask.join == join);
    }
  }
  CHECK(keyframeRequest(true, true) == "<OMTHX Keyframe=\"true\" Stream=\"preview\" Reason=\"join\" />");
  CHECK(keyframeRequest(false, false) == "<OMTHX Keyframe=\"true\" Stream=\"full\" Reason=\"loss\" />");

  REQUIRE(parseKeyframeRequest("<OMTHX Keyframe=\"true\" />", ask));
  CHECK(ask.full);
  CHECK(ask.preview);
  CHECK_FALSE(ask.join);
  REQUIRE(parseKeyframeRequest("<OMTHX Keyframe=\"true\" Stream=\"preview\" /><Other Reason=\"join\" />", ask));
  CHECK_FALSE(ask.full);
  CHECK(ask.preview);
  CHECK_FALSE(ask.join);
  REQUIRE(parseKeyframeRequest("<OMTHX Keyframe=\"true\" Reason=\"join\" />", ask));
  CHECK(ask.full);
  CHECK(ask.preview);
  CHECK_FALSE(ask.join);
  CHECK_FALSE(parseKeyframeRequest("<OMTHX Echo=\"5\" />", ask));
  CHECK_FALSE(parseKeyframeRequest("<OMTHX Keyframe=\"false\" />", ask));
  CHECK_FALSE(parseKeyframeRequest("<OMTHX Keyframe=\"true\"", ask));
}

TEST_CASE("copyNv12 drops row padding and stretches limited range to full") {
  const VideoFormat f{4, 2, 60, 1, false};
  const std::vector<uint8_t> y{16, 235, 126, 0, 9, 9, 16, 235, 126, 255, 9, 9};  // stride 6
  const std::vector<uint8_t> uv{16, 240, 128, 128, 9, 9};                          // stride 6
  Nv12 out;
  copyNv12(f, y.data(), 6, uv.data(), 6, false, out);
  CHECK(out.width == 4);
  CHECK(out.height == 2);
  CHECK(out.y == std::vector<uint8_t>{0, 255, 128, 0, 0, 255, 128, 255});
  CHECK(out.uv == std::vector<uint8_t>{1, 255, 128, 128});  // chroma 16 rounds to 1
  copyNv12(f, y.data(), 6, uv.data(), 6, true, out);
  CHECK(out.y == std::vector<uint8_t>{16, 235, 126, 0, 16, 235, 126, 255});
  CHECK_THROWS_AS(copyNv12(VideoFormat{3, 2, 60, 1, false}, y.data(), 6, uv.data(), 6, true, out),
                  std::invalid_argument);
}

TEST_CASE("KeyframePolicy: first frame, requests limited to one per 200 ms, new drops, every 10 s") {
  KeyframePolicy p;
  CHECK(p.next(0, 0, false));          // first frame
  CHECK_FALSE(p.next(16, 0, false));
  CHECK_FALSE(p.next(100, 0, true));   // asked, but 200 ms have not passed
  CHECK(p.next(200, 0, false));        // the waiting request is served
  CHECK_FALSE(p.next(216, 0, false));
  CHECK(p.next(2400, 1, false));        // libomt dropped a frame, 2 s after the last trouble: served at once
  CHECK_FALSE(p.next(2416, 1, false));  // same drop count: nothing new
  CHECK_FALSE(p.next(5000, 1, false));  // 2 seconds after the drop: no longer a reason
  CHECK_FALSE(p.next(12399, 1, false));
  CHECK(p.next(12400, 1, false));       // 10 seconds since the last keyframe
}

TEST_CASE("KeyframePolicy: trouble that keeps coming backs off to one keyframe per 2 s") {
  KeyframePolicy p;
  CHECK(p.next(0, 0, false));
  std::vector<int64_t> keys;
  uint64_t dropped = 0;
  for (int64_t t = 10; t <= 9000; t += 10) {  // a drop or a request every 10 ms
    const bool drop = t % 20 == 0;
    if (p.next(t, dropped += drop, !drop)) keys.push_back(t);
  }
  CHECK(keys == std::vector<int64_t>{200, 600, 1400, 3000, 5000, 7000, 9000});  // 200, 400, 800, 1600, then 2 s
}

TEST_CASE("KeyframePolicy: after 2 s without trouble the gap is 200 ms again") {
  KeyframePolicy p;
  CHECK(p.next(0, 0, false));
  uint64_t dropped = 0;
  for (int64_t t = 10; t <= 3000; t += 10) p.next(t, ++dropped, false);  // keyframes up to 3000: the gap is 2 s
  CHECK_FALSE(p.next(3100, ++dropped, false));  // trouble 100 ms after the last: no quiet spell, 2 s gap
  CHECK_FALSE(p.next(4990, dropped, false));
  CHECK(p.next(5000, dropped, false));
  CHECK(p.next(15000, dropped, false));         // periodic; the last trouble was at 3100
  CHECK_FALSE(p.next(15100, ++dropped, false));
  CHECK(p.next(15200, dropped, false));         // the quiet spell started the gap at 200 ms again
}

TEST_CASE("KeyframePolicy: a join or the app gets a keyframe within 200 ms during back-off, and leaves it as it was") {
  KeyframePolicy p;
  CHECK(p.next(0, 0, false));
  uint64_t dropped = 0;
  int64_t last = 0;
  for (int64_t t = 10; t <= 3000; t += 10) {
    if (p.next(t, ++dropped, false)) last = t;
  }
  REQUIRE(last == 3000);  // the gap is now 2 s
  CHECK_FALSE(p.next(3100, ++dropped, false, true));  // a receiver joined, 100 ms after the last keyframe
  CHECK(p.next(3200, ++dropped, false));              // served at 200 ms, not 2 s
  CHECK_FALSE(p.next(5190, ++dropped, false));        // the trouble goes on at the 2 s gap
  CHECK(p.next(5200, ++dropped, false));
  CHECK(p.next(5400, dropped, false, true));          // the app asked: 200 ms
}

TEST_CASE("KeyframePolicy: a join is served on the next frame, even right after a keyframe") {
  KeyframePolicy p;
  CHECK(p.next(0, 0, false));
  CHECK(p.next(16, 0, false, false, true));
}

TEST_CASE("KeyframePolicy: only one join is served per 100 ms; repeats are loss") {
  KeyframePolicy p;
  CHECK(p.next(0, 0, false));
  CHECK(p.next(16, 0, false, false, true));
  CHECK_FALSE(p.next(50, 0, false, false, true));
  CHECK_FALSE(p.next(100, 0, false));
  CHECK(p.next(116, 0, false));       // 100 ms since the last join keyframe
  CHECK_FALSE(p.next(132, 0, true));
  CHECK(p.next(316, 0, true));        // loss waits 200 ms from the join keyframe
}

TEST_CASE("KeyframePolicy: a join leaves the back-off gap as it was") {
  KeyframePolicy p;
  CHECK(p.next(0, 0, false));
  uint64_t dropped = 0;
  int64_t last = 0;
  for (int64_t t = 10; t <= 3000; t += 10) {
    if (p.next(t, ++dropped, false)) last = t;
  }
  REQUIRE(last == 3000);  // the gap is now 2 s
  CHECK(p.next(3100, dropped, false, false, true));
  CHECK_FALSE(p.next(3110, ++dropped, false));
  CHECK_FALSE(p.next(5099, dropped, false));
  CHECK(p.next(5100, dropped, false));
}

TEST_CASE("RetryGate: a new gate is open, and one failure closes it for 30 s") {
  RetryGate g;
  CHECK_FALSE(g.closed(0));
  CHECK_FALSE(g.closed(1'000'000));  // open until something fails
  g.fail(5'000);
  CHECK(g.closed(5'000));
  CHECK(g.closed(34'999));
  CHECK_FALSE(g.closed(35'000));  // at exactly the delay it is open again
}

TEST_CASE("RetryGate: every failure in a row doubles the delay, up to 10 min") {
  RetryGate g;
  g.fail(0);
  CHECK(g.closed(29'999));            // 30 s
  CHECK_FALSE(g.closed(30'000));
  g.fail(30'000);
  CHECK(g.closed(89'999));            // 60 s
  CHECK_FALSE(g.closed(90'000));
  g.fail(90'000);
  CHECK(g.closed(209'999));           // 120 s
  CHECK_FALSE(g.closed(210'000));
  g.fail(210'000);
  CHECK(g.closed(449'999));           // 240 s
  CHECK_FALSE(g.closed(450'000));
  g.fail(450'000);
  CHECK(g.closed(929'999));           // 480 s
  CHECK_FALSE(g.closed(930'000));
  g.fail(930'000);
  CHECK(g.closed(1'529'999));         // 10 min, the cap
  CHECK_FALSE(g.closed(1'530'000));
  g.fail(1'530'000);
  CHECK(g.closed(2'129'999));         // still 10 min
  CHECK_FALSE(g.closed(2'130'000));
}

TEST_CASE("RetryGate: a success puts the delay back to 30 s") {
  RetryGate g;
  g.fail(0);
  g.fail(30'000);  // the delay is now 120 s
  g.succeed();
  g.fail(100'000);
  CHECK(g.closed(129'999));
  CHECK_FALSE(g.closed(130'000));  // 30 s again
  g.fail(130'000);
  CHECK(g.closed(189'999));
  CHECK_FALSE(g.closed(190'000));  // and it doubles from there
}

TEST_CASE("RetryGate: a latched gate never opens again") {
  RetryGate g;
  g.latch();
  CHECK(g.closed(0));
  CHECK(g.closed(1'000'000'000'000));
  g.succeed();
  CHECK(g.closed(1'000'000'000'000));  // a success does not undo the latch
}

TEST_CASE("BitrateGovernor: the first call only records the drop count") {
  BitrateGovernor g;
  CHECK_FALSE(g.next(0, 7));
  CHECK(g.percent() == 100);
  CHECK_FALSE(g.next(16, 7));
  CHECK(g.percent() == 100);
}

TEST_CASE("BitrateGovernor: a burst of drops shorter than 1 s changes nothing") {
  BitrateGovernor g;
  CHECK_FALSE(g.next(0, 0));
  for (int64_t t = 100; t <= 900; t += 100) CHECK_FALSE(g.next(t, static_cast<uint64_t>(t / 100)));
  CHECK(g.percent() == 100);           // drops rose for 800 ms: the spell never reached 1 s
  CHECK_FALSE(g.next(1'000, 9));       // the burst stopped: no step down this call either
  CHECK(g.percent() == 100);
}

TEST_CASE("BitrateGovernor: sustained trouble steps down once a second to the floor") {
  BitrateGovernor g;
  CHECK_FALSE(g.next(0, 0));
  std::vector<int64_t> steps;
  for (int64_t t = 100; t <= 10'000; t += 100) {
    if (g.next(t, static_cast<uint64_t>(t / 100))) steps.push_back(t);
  }
  CHECK(steps == std::vector<int64_t>{1'100, 2'100, 3'100, 4'100});  // one per kStepMs
  CHECK(g.percent() == 40);             // 100, 75, 56, 42, then the floor
}

TEST_CASE("BitrateGovernor: 2 s without a rise ends the spell and the next one starts afresh") {
  BitrateGovernor g;
  CHECK_FALSE(g.next(0, 0));
  CHECK_FALSE(g.next(100, 1));          // the spell starts here
  CHECK(g.next(1'100, 2));              // 1 s of trouble: one step down
  CHECK(g.percent() == 75);
  CHECK_FALSE(g.next(3'100, 2));        // 2 s without a rise: the spell has ended, and no step up yet
  CHECK_FALSE(g.next(3'200, 3));        // a new spell, less than 1 s old: no step
  CHECK(g.percent() == 75);
  CHECK(g.next(4'200, 4));              // the new spell is 1 s old
  CHECK(g.percent() == 56);
}

TEST_CASE("BitrateGovernor: 10 s of quiet and no change steps the bitrate up to 100") {
  BitrateGovernor g;
  CHECK_FALSE(g.next(0, 0));
  for (int64_t t = 100; t <= 5'000; t += 100) g.next(t, static_cast<uint64_t>(t / 100));
  REQUIRE(g.percent() == 40);
  CHECK_FALSE(g.next(14'999, 50));      // 9 999 ms since the last rise and the last change
  CHECK(g.next(15'000, 50));            // step up
  CHECK(g.percent() == 60);
  CHECK(g.next(25'000, 50));
  CHECK(g.percent() == 80);
  CHECK(g.next(35'000, 50));
  CHECK(g.percent() == 100);
  CHECK_FALSE(g.next(45'000, 50));      // already at 100
}

TEST_CASE("BitrateGovernor: a drop count that goes down is the new baseline, with no step") {
  BitrateGovernor g;
  CHECK_FALSE(g.next(0, 0));
  CHECK_FALSE(g.next(100, 500));        // the spell starts
  CHECK(g.next(1'100, 501));            // one step down
  CHECK(g.percent() == 75);
  CHECK_FALSE(g.next(1'200, 2));        // libomt restarted its count: baseline only
  CHECK(g.percent() == 75);
  CHECK_FALSE(g.next(1'300, 3));        // rising from the new baseline, too soon to step again
  CHECK(g.percent() == 75);
  CHECK(g.next(2'200, 4));
  CHECK(g.percent() == 56);
}

TEST_CASE("ReceiverCongestion: a first sighting is a baseline") {
  ReceiverCongestion c;
  ConnectionDrops rows[] = {{1, false, 5}};
  c.update(0, rows, false);
  CHECK(c.fullDropped() == 0);
  CHECK(c.previewDropped() == 0);
  CHECK(c.uplinkDropped() == 0);
  CHECK(c.totalDropped() == 0);
}

TEST_CASE("ReceiverCongestion: one of two full receivers dropping is keyframe trouble, not uplink trouble") {
  ReceiverCongestion c;
  ConnectionDrops rows[] = {{1, false, 0}, {2, false, 0}};
  c.update(0, rows, false);
  rows[0].dropped = 3;
  c.update(16, rows, false);
  CHECK(c.fullDropped() == 3);
  CHECK(c.uplinkDropped() == 0);
  CHECK(c.totalDropped() == 3);
}

TEST_CASE("ReceiverCongestion: both full receivers dropping within 2 s is uplink trouble") {
  ReceiverCongestion c;
  ConnectionDrops rows[] = {{1, false, 0}, {2, false, 0}};
  c.update(0, rows, false);
  rows[0].dropped = 1;
  c.update(100, rows, false);
  CHECK(c.uplinkDropped() == 0);
  rows[1].dropped = 2;
  c.update(1'500, rows, false);
  CHECK(c.uplinkDropped() == 2);
  c.update(1'600, rows, false);
  CHECK(c.uplinkDropped() == 2);
  rows[1].dropped = 3;
  c.update(3'700, rows, false);  // the first receiver's drop is over 2 s old
  CHECK(c.uplinkDropped() == 2);
  CHECK(c.fullDropped() == 4);
}

TEST_CASE("ReceiverCongestion: one full receiver behaves as before") {
  ReceiverCongestion c;
  ConnectionDrops rows[] = {{1, false, 0}};
  c.update(0, rows, false);
  rows[0].dropped = 4;
  c.update(16, rows, false);
  CHECK(c.uplinkDropped() == 4);
  CHECK(c.fullDropped() == 4);
}

TEST_CASE("ReceiverCongestion: preview drops stay on the preview stream while it runs") {
  ReceiverCongestion c;
  ConnectionDrops rows[] = {{1, false, 0}, {2, true, 0}};
  c.update(0, rows, true);
  rows[1].dropped = 5;
  c.update(16, rows, true);
  CHECK(c.previewDropped() == 5);
  CHECK(c.fullDropped() == 0);
  CHECK(c.uplinkDropped() == 0);
  CHECK(c.totalDropped() == 5);
}

TEST_CASE("ReceiverCongestion: preview receivers count as full while preview is not running") {
  ReceiverCongestion c;
  ConnectionDrops rows[] = {{1, false, 0}, {2, true, 0}};
  c.update(0, rows, false);
  rows[0].dropped = rows[1].dropped = 1;
  c.update(16, rows, false);
  CHECK(c.fullDropped() == 2);
  CHECK(c.uplinkDropped() == 2);
  CHECK(c.previewDropped() == 0);
}

TEST_CASE("ReceiverCongestion: class flip keeps the baseline") {
  ReceiverCongestion c;
  ConnectionDrops rows[] = {{1, false, 7}};
  c.update(0, rows, true);
  rows[0].preview = true;
  c.update(16, rows, true);
  CHECK(c.fullDropped() == 0);
  CHECK(c.previewDropped() == 0);
  CHECK(c.uplinkDropped() == 0);
  CHECK(c.totalDropped() == 0);
  rows[0].dropped = 9;
  c.update(32, rows, true);
  CHECK(c.previewDropped() == 2);
}

TEST_CASE("ReceiverCongestion: vanished connections are forgotten; counters never go down") {
  ReceiverCongestion c;
  ConnectionDrops rows[] = {{1, false, 4}};
  c.update(0, rows, false);
  c.update(16, {}, false);
  rows[0].dropped = 6;
  c.update(32, rows, false);
  CHECK(c.totalDropped() == 0);
  rows[0].dropped = 2;
  c.update(48, rows, false);
  CHECK(c.totalDropped() == 0);
  rows[0].dropped = 3;
  c.update(64, rows, false);
  CHECK(c.totalDropped() == 1);
  c.update(80, {}, false);
  CHECK(c.totalDropped() == 1);
}

TEST_CASE("IdleGate: sends while a receiver is connected") {
  IdleGate g;
  CHECK(g.next(0, true) == IdleGate::Step::Send);
  CHECK(g.next(16, true) == IdleGate::Step::Send);
}

TEST_CASE("IdleGate: skips while idle, closes once after 10 s, resumes with a keyframe") {
  IdleGate g;
  CHECK(g.next(0, true) == IdleGate::Step::Send);
  CHECK(g.next(100, false) == IdleGate::Step::Skip);
  CHECK(g.next(10'099, false) == IdleGate::Step::Skip);
  CHECK(g.next(10'100, false) == IdleGate::Step::SkipAndClose);
  CHECK(g.next(10'116, false) == IdleGate::Step::Skip);
  CHECK(g.next(20'000, true) == IdleGate::Step::Resume);
  CHECK(g.next(20'016, true) == IdleGate::Step::Send);
}

TEST_CASE("IdleGate: a receiver back within 10 s resumes without a close, and the next spell starts afresh") {
  IdleGate g;
  CHECK(g.next(0, false) == IdleGate::Step::Skip);
  CHECK(g.next(5'000, false) == IdleGate::Step::Skip);
  CHECK(g.next(5'016, true) == IdleGate::Step::Resume);
  CHECK(g.next(6'000, false) == IdleGate::Step::Skip);
  CHECK(g.next(15'999, false) == IdleGate::Step::Skip);
  CHECK(g.next(16'000, false) == IdleGate::Step::SkipAndClose);
}

#include <cstdlib>
#include <stdexcept>

namespace {
std::vector<uint8_t> flat(int w, int h, uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
  std::vector<uint8_t> v(static_cast<size_t>(w) * h * 4);
  for (size_t i = 0; i < v.size(); i += 4) {
    v[i] = b;
    v[i + 1] = g;
    v[i + 2] = r;
    v[i + 3] = a;
  }
  return v;
}
bool near(int value, int want) { return std::abs(value - want) <= 4; }
}  // namespace

TEST_CASE("pack lays out fill, padding and alpha, and unpack reverses it") {
  const VideoFormat f{64, 40, 60, 1, true};  // alphaTop(40) is 48, so the coded height is 96
  std::vector<uint8_t> src = flat(64, 40, 200, 100, 50, 255);
  for (int y = 0; y < 40; ++y)
    for (int x = 0; x < 32; ++x) src[(static_cast<size_t>(y) * 64 + x) * 4 + 3] = 128;  // left half see-through

  Packer packer;
  Nv12 pic;
  packer.pack(f, src, false, pic);
  REQUIRE(pic.width == 64);
  REQUIRE(pic.height == 96);
  REQUIRE(pic.y.size() == 64u * 96);
  REQUIRE(pic.uv.size() == 64u * 48);

  // alpha picture: brightness is alpha, colour is neutral
  CHECK(pic.y[48 * 64 + 0] == 128);
  CHECK(pic.y[48 * 64 + 63] == 255);
  CHECK(pic.y[(48 + 39) * 64 + 0] == 128);
  CHECK(pic.uv[24 * 64 + 10] == 128);
  CHECK(pic.uv[47 * 64 + 63] == 128);
  // padding rows repeat the row above them, in both halves
  CHECK(pic.y[40 * 64 + 5] == pic.y[39 * 64 + 5]);
  CHECK(pic.y[47 * 64 + 60] == pic.y[39 * 64 + 60]);
  CHECK(pic.y[(48 + 40) * 64 + 0] == 128);
  CHECK(pic.y[95 * 64 + 63] == 255);

  std::vector<uint8_t> back;
  packer.unpack(f, pic, back);
  REQUIRE(back.size() == src.size());
  const size_t solid = (20 * 64 + 48) * 4;  // right half: colour as sent, alpha exact
  CHECK(near(back[solid], 200));
  CHECK(near(back[solid + 1], 100));
  CHECK(near(back[solid + 2], 50));
  CHECK(back[solid + 3] == 255);
  const size_t half = (20 * 64 + 8) * 4;  // left half: colour was multiplied by 128/255
  CHECK(near(back[half], 100));
  CHECK(near(back[half + 1], 50));
  CHECK(near(back[half + 2], 25));
  CHECK(back[half + 3] == 128);
}

TEST_CASE("pack without alpha keeps the display size and uses full range") {
  const VideoFormat f{32, 18, 60, 1, false};
  Packer packer;
  Nv12 pic;
  packer.pack(f, flat(32, 18, 255, 255, 255, 7), false, pic);  // the alpha byte is ignored
  CHECK(pic.height == 18);
  CHECK(pic.y[0] >= 254);  // limited range would give 235
  CHECK(near(pic.uv[0], 128));
  packer.pack(f, flat(32, 18, 0, 0, 0, 255), false, pic);
  CHECK(pic.y[0] <= 1);  // limited range would give 16
  std::vector<uint8_t> back;
  packer.unpack(f, pic, back);
  CHECK(back[3] == 255);
}

TEST_CASE("Packer rebuilds each direction's converter when the size changes") {
  const VideoFormat big{64, 32, 60, 1, false};
  const VideoFormat small{32, 16, 60, 1, false};
  Packer packer;
  Nv12 pic;
  std::vector<uint8_t> back;
  packer.pack(big, flat(64, 32, 200, 100, 50, 255), false, pic);
  REQUIRE(pic.y.size() == 64u * 32);
  REQUIRE(pic.uv.size() == 64u * 32 / 2);
  packer.unpack(big, pic, back);
  REQUIRE(back.size() == 64u * 32 * 4);
  packer.pack(small, flat(32, 16, 200, 100, 50, 255), false, pic);
  REQUIRE(pic.y.size() == 32u * 16);
  REQUIRE(pic.uv.size() == 32u * 16 / 2);
  packer.unpack(small, pic, back);
  REQUIRE(back.size() == 32u * 16 * 4);
  packer.pack(big, flat(64, 32, 200, 100, 50, 255), false, pic);
  REQUIRE(pic.y.size() == 64u * 32);
  packer.unpack(big, pic, back);
  REQUIRE(back.size() == 64u * 32 * 4);
  CHECK(near(back[0], 200));
}

TEST_CASE("pack trusts a premultiplied source and rejects sizes it cannot pack") {
  const VideoFormat f{32, 18, 60, 1, true};
  Packer packer;
  Nv12 a, b;
  const std::vector<uint8_t> src = flat(32, 18, 60, 60, 60, 128);
  packer.pack(f, src, true, a);   // already premultiplied: colour untouched
  packer.pack(f, src, false, b);  // straight: colour scaled by alpha
  CHECK(a.y[0] > b.y[0]);
  CHECK_THROWS_AS(packer.pack(VideoFormat{31, 18, 60, 1, false}, src, false, a), std::invalid_argument);
  CHECK_THROWS_AS(packer.pack(f, std::vector<uint8_t>(10), false, a), std::invalid_argument);
  Nv12 small;
  small.width = 32;
  small.height = 18;  // too short for a picture with alpha
  std::vector<uint8_t> out;
  CHECK_THROWS_AS(packer.unpack(f, small, out), std::invalid_argument);
}

TEST_CASE("pack leaves opaque pixels as sent and turns fully transparent ones black") {
  const VideoFormat f{32, 18, 60, 1, true};
  Packer packer;
  Nv12 straight, premultiplied;
  const std::vector<uint8_t> opaque = flat(32, 18, 200, 100, 50, 255);
  packer.pack(f, opaque, false, straight);
  packer.pack(f, opaque, true, premultiplied);
  CHECK(straight.y == premultiplied.y);
  CHECK(straight.uv == premultiplied.uv);

  packer.pack(f, flat(32, 18, 200, 100, 50, 0), false, straight);
  CHECK(straight.y[0] <= 1);              // fill: black
  CHECK(near(straight.uv[0], 128));
  CHECK(straight.y[32 * 32] == 0);        // alphaTop(18) is 32: first row of the alpha picture

  // Premultiplying runs in bands of rows: every row of a flat half-transparent picture must come out the same.
  packer.pack(f, flat(32, 18, 200, 100, 50, 128), false, straight);
  packer.pack(f, flat(32, 18, 100, 50, 25, 128), true, premultiplied);
  for (int r = 0; r < 18; ++r) {
    CAPTURE(r);
    CHECK(straight.y[static_cast<size_t>(r) * 32] == straight.y[0]);
    CHECK(near(straight.y[static_cast<size_t>(r) * 32 + 31], premultiplied.y[0]));
  }
}

TEST_CASE("packUyvy re-ranges without a colour matrix and unpackUyvy reverses it") {
  const VideoFormat f{4, 2, 60, 1, false};
  // Rows 10 bytes apart: white then black. Chroma 64 over 192 on the left pair, neutral on the right.
  const std::vector<uint8_t> src{64,  235, 64,  235, 128, 16, 128, 16, 9, 9,
                                 192, 235, 192, 235, 128, 16, 128, 16, 9, 9};
  Nv12 pic;
  packUyvy(f, src.data(), 10, nullptr, 0, false, pic);
  CHECK(pic.height == 2);
  CHECK(pic.y == std::vector<uint8_t>{255, 255, 0, 0, 255, 255, 0, 0});
  CHECK(pic.uv == std::vector<uint8_t>{128, 128, 128, 128});  // 64 and 192 are 55 and 201 in full range: mean 128

  std::vector<uint8_t> back;
  unpackUyvy(f, pic, back);
  CHECK(back == std::vector<uint8_t>{128, 235, 128, 235, 128, 16, 128, 16, 128, 235, 128, 235, 128, 16, 128, 16});
  CHECK_THROWS_AS(packUyvy(VideoFormat{3, 2, 60, 1, false}, src.data(), 10, nullptr, 0, false, pic),
                  std::invalid_argument);
  CHECK_THROWS_AS(packUyvy(f, src.data(), 7, nullptr, 0, false, pic), std::invalid_argument);
}

TEST_CASE("packUyvy stacks the alpha plane and premultiplies straight colour in YUV") {
  const VideoFormat f{64, 40, 60, 1, true};  // alphaTop(40) is 48, so the coded height is 96
  const int stride = 140, alphaStride = 70;  // both padded
  std::vector<uint8_t> uyvy(static_cast<size_t>(stride) * 40), alpha(static_cast<size_t>(alphaStride) * 40);
  for (int r = 0; r < 40; ++r) {
    for (int x = 0; x < 64; ++x) {
      uint8_t* p = &uyvy[static_cast<size_t>(r) * stride + 2 * x];
      p[0] = x % 2 ? 200 : 60;  // U before an even pixel's luma, V before an odd one's
      p[1] = 235;
      alpha[static_cast<size_t>(r) * alphaStride + x] = x < 32 ? 128 : 255;  // left half see-through
    }
  }
  Nv12 straight, premultiplied;
  packUyvy(f, uyvy.data(), stride, alpha.data(), alphaStride, false, straight);
  packUyvy(f, uyvy.data(), stride, alpha.data(), alphaStride, true, premultiplied);
  REQUIRE(straight.height == 96);
  // alpha picture: brightness is alpha, colour is neutral, padding rows repeat the row above
  CHECK(straight.y[48 * 64 + 0] == 128);
  CHECK(straight.y[48 * 64 + 63] == 255);
  CHECK(straight.y[95 * 64 + 63] == 255);
  CHECK(straight.uv[24 * 64 + 10] == 128);
  CHECK(straight.y[47 * 64 + 5] == straight.y[39 * 64 + 5]);
  // opaque half as sent; see-through half: luma and the distance from neutral chroma scaled by 128/255
  CHECK(straight.y[20 * 64 + 40] == premultiplied.y[20 * 64 + 40]);
  CHECK(premultiplied.y[20 * 64 + 8] == 255);
  CHECK(straight.y[20 * 64 + 8] == 128);
  const int u = premultiplied.uv[10 * 64 + 8], v = premultiplied.uv[10 * 64 + 9];
  CHECK(near(straight.uv[10 * 64 + 8], 128 + (u - 128) * 128 / 255));
  CHECK(near(straight.uv[10 * 64 + 9], 128 + (v - 128) * 128 / 255));

  std::vector<uint8_t> back;
  unpackUyvy(f, straight, back);
  const size_t plane = 64u * 2 * 40;
  REQUIRE(back.size() == plane + 64u * 40);
  CHECK(back[plane + 20 * 64 + 8] == 128);  // the alpha plane follows the UYVY plane
  CHECK(back[plane + 20 * 64 + 40] == 255);
  CHECK(back[20 * 128 + 2 * 40 + 1] == 235);                       // opaque luma
  CHECK(near(back[20 * 128 + 2 * 8 + 1], 16 + 219 * 128 / 255));  // see-through luma stays premultiplied
  CHECK_THROWS_AS(packUyvy(f, uyvy.data(), stride, nullptr, 0, false, straight), std::invalid_argument);
}

TEST_CASE("pack with a separate alpha plane keeps the fill at display size") {
  const VideoFormat f{64, 40, 60, 1, true};
  std::vector<uint8_t> src = flat(64, 40, 200, 100, 50, 255);
  for (int y = 0; y < 40; ++y)
    for (int x = 0; x < 32; ++x) src[(static_cast<size_t>(y) * 64 + x) * 4 + 3] = 128;  // left half see-through

  Packer packer;
  Nv12 fill, stacked;
  std::vector<uint8_t> alpha;
  packer.pack(f, src, false, fill, &alpha);
  packer.pack(f, src, false, stacked);
  REQUIRE(fill.height == 40);
  REQUIRE(fill.y.size() == 64u * 40);
  REQUIRE(fill.uv.size() == 64u * 20);
  REQUIRE(alpha.size() == 64u * 40);
  // the fill is the top of the stacked picture, and the alpha plane is its alpha half
  CHECK(std::equal(fill.y.begin(), fill.y.end(), stacked.y.begin()));
  CHECK(std::equal(fill.uv.begin(), fill.uv.end(), stacked.uv.begin()));
  CHECK(std::equal(alpha.begin(), alpha.end(), stacked.y.begin() + 48 * 64));
  CHECK(alpha[20 * 64 + 8] == 128);
  CHECK(alpha[20 * 64 + 40] == 255);

  std::vector<uint8_t> back, backStacked;
  packer.unpack(f, fill, back, alpha.data());
  packer.unpack(f, stacked, backStacked);
  CHECK(back == backStacked);
  CHECK(back[(20 * 64 + 8) * 4 + 3] == 128);
  CHECK_THROWS_AS(packer.unpack(f, fill, back), std::invalid_argument);  // too short to hold stacked alpha

  // Without alpha in the format, the alpha plane is left alone.
  std::vector<uint8_t> untouched;
  packer.pack(VideoFormat{64, 40, 60, 1, false}, src, false, fill, &untouched);
  CHECK(fill.height == 40);
  CHECK(untouched.empty());
}

TEST_CASE("packUyvy with a separate alpha plane, and unpackUyvy back to UYVA") {
  const VideoFormat f{64, 40, 60, 1, true};
  const int stride = 140, alphaStride = 70;  // both padded
  std::vector<uint8_t> uyvy(static_cast<size_t>(stride) * 40), alpha(static_cast<size_t>(alphaStride) * 40);
  for (int r = 0; r < 40; ++r) {
    for (int x = 0; x < 64; ++x) {
      uint8_t* p = &uyvy[static_cast<size_t>(r) * stride + 2 * x];
      p[0] = x % 2 ? 200 : 60;
      p[1] = 235;
      alpha[static_cast<size_t>(r) * alphaStride + x] = x < 32 ? 128 : 255;
    }
  }
  Nv12 fill, stacked;
  std::vector<uint8_t> plane;
  packUyvy(f, uyvy.data(), stride, alpha.data(), alphaStride, false, fill, &plane);
  packUyvy(f, uyvy.data(), stride, alpha.data(), alphaStride, false, stacked);
  REQUIRE(fill.height == 40);
  REQUIRE(plane.size() == 64u * 40);  // the padding is gone
  CHECK(std::equal(fill.y.begin(), fill.y.end(), stacked.y.begin()));
  CHECK(std::equal(fill.uv.begin(), fill.uv.end(), stacked.uv.begin()));
  CHECK(plane[20 * 64 + 8] == 128);
  CHECK(plane[39 * 64 + 63] == 255);

  std::vector<uint8_t> back, backStacked;
  unpackUyvy(f, fill, back, plane.data());
  unpackUyvy(f, stacked, backStacked);
  CHECK(back == backStacked);
  REQUIRE(back.size() == 64u * 2 * 40 + 64u * 40);
}

TEST_CASE("checkNv12Picture accepts a matching picture and rejects one that does not") {
  const VideoFormat f{64, 40, 60, 1, false};
  Nv12 pic;
  pic.width = 64;
  pic.height = 40;
  pic.y.assign(64u * 40, 0);
  pic.uv.assign(64u * 20, 128);
  CHECK_NOTHROW(checkNv12Picture(f, pic, nullptr));

  Nv12 narrow = pic;
  narrow.width = 32;
  CHECK_THROWS_AS(checkNv12Picture(f, narrow, nullptr), std::invalid_argument);
  Nv12 shorter = pic;
  shorter.height = 20;
  CHECK_THROWS_AS(checkNv12Picture(f, shorter, nullptr), std::invalid_argument);
  Nv12 lessY = pic, lessUv = pic;
  lessY.y.pop_back();
  lessUv.uv.pop_back();
  CHECK_THROWS_AS(checkNv12Picture(f, lessY, nullptr), std::invalid_argument);
  CHECK_THROWS_AS(checkNv12Picture(f, lessUv, nullptr), std::invalid_argument);
  CHECK_THROWS_AS(checkNv12Picture(VideoFormat{65, 40, 60, 1, false}, pic, nullptr), std::invalid_argument);
  CHECK_THROWS_AS(checkNv12Picture(VideoFormat{64, 39, 60, 1, false}, pic, nullptr), std::invalid_argument);

  // Alpha stacked under the fill: codedHeight rows, no separate plane.
  const VideoFormat keyed{64, 40, 60, 1, true};
  Nv12 stacked;
  stacked.width = 64;
  stacked.height = codedHeight(keyed);
  stacked.y.assign(64u * stacked.height, 0);
  stacked.uv.assign(64u * stacked.height / 2, 128);
  CHECK_NOTHROW(checkNv12Picture(keyed, stacked, nullptr));

  // Alpha in its own plane: the picture stays at the display height.
  const std::vector<uint8_t> alpha(64u * 40, 255);
  CHECK_NOTHROW(checkNv12Picture(keyed, pic, alpha.data()));
  CHECK_THROWS_AS(checkNv12Picture(keyed, pic, nullptr), std::invalid_argument);  // no room under the fill
}

TEST_CASE("mulDiv255 equals the rounded divide it replaces, for every value and alpha") {
  int wrong = 0;
  for (unsigned v = 0; v < 256; ++v)
    for (unsigned a = 0; a < 256; ++a) wrong += mulDiv255(v, a) != (v * a + 127) / 255;
  CHECK(wrong == 0);
}
