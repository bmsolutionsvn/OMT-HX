// Sends a moving test picture as an OMT or OMT-HX source and prints what the sender measures.
#ifdef _WIN32
#include <windows.h>

#include <d3d11.h>
#include <timeapi.h>
#include <wrl/client.h>
#endif

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "omthx/omthx.h"
#include "pattern.h"
#include "pacing.h"
#include "tick.h"

using namespace omthx;

namespace {
[[noreturn]] void usage() {
  std::puts("omthx-send [--name TEXT] [--mode hx|full] [--codec hevc|h264] [--quality low|medium|high]\n"
            "           [--size WxH] [--fps N] [--alpha] [--tone] [--tick] [--gpu | --uyvy] [--seconds N]\n"
            "           [--until-watched N]\n"
            "Defaults: --name \"OMT-HX Test\" --mode hx --codec hevc --quality medium --size 1920x1080 --fps 60,\n"
            "runs until Ctrl+C. --codec is ignored with --mode full.\n"
            "--tone adds a 1 kHz tone at -20 dBFS, stereo, 48 kHz.\n"
            "--tick sends a white picture and a 50 ms beep at the start of each second, stamped alike, for\n"
            "omthx-recv --tick to measure audio and video delay and how far apart they arrive.\n"
            "--gpu (Windows, no --alpha) sends D3D11 textures with sendVideoD3D11, as BreadCamera and desktop\n"
            "capture do: the picture never comes to memory.\n"
            "--uyvy (no --alpha, not with --gpu) sends UYVY pictures from memory with sendVideoUyvy, as an SDI or\n"
            "NDI input does: no GPU before the encoder.\n"
            "--until-watched N stops once receivers have been connected for N seconds, or 3 s after the last\n"
            "one left, so a receiver on another PC sets the pace; --seconds then caps the wait.\n");
  std::exit(2);
}

// BGRA to UYVY, BT.709 limited range (what an SDI card delivers). Once per looped picture, so plain C++.
std::vector<uint8_t> toUyvy(const std::vector<uint8_t>& bgra, int w, int h) {
  std::vector<uint8_t> out(static_cast<size_t>(w) * h * 2);
  auto yOf = [](double r, double g, double b) { return 16 + 219 * (0.2126 * r + 0.7152 * g + 0.0722 * b) / 255; };
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; x += 2) {
      const uint8_t* p = bgra.data() + (static_cast<size_t>(y) * w + x) * 4;
      const double r = (p[2] + p[6]) / 2.0, g = (p[1] + p[5]) / 2.0, b = (p[0] + p[4]) / 2.0;
      const double yy = yOf(r, g, b);
      const double u = 128 + 224 * (b - (yy - 16) * 255 / 219) / 255 / 1.8556;
      const double v = 128 + 224 * (r - (yy - 16) * 255 / 219) / 255 / 1.5748;
      uint8_t* o = out.data() + (static_cast<size_t>(y) * w + x) * 2;
      o[0] = static_cast<uint8_t>(std::clamp(u, 16.0, 240.0));
      o[1] = static_cast<uint8_t>(std::clamp(yOf(p[2], p[1], p[0]), 16.0, 235.0));
      o[2] = static_cast<uint8_t>(std::clamp(v, 16.0, 240.0));
      o[3] = static_cast<uint8_t>(std::clamp(yOf(p[6], p[5], p[4]), 16.0, 235.0));
    }
  }
  return out;
}
}  // namespace

int main(int argc, char** argv) {
  std::string name = "OMT-HX Test";
  Mode mode = Mode::Hx;
  Quality quality = Quality::Medium;
  Codec codec = Codec::Hevc;
  VideoFormat f{1920, 1080, 60, 1, false};
  int seconds = 0;
  bool tone = false;
  bool tick = false;
  bool gpu = false;
  bool uyvy = false;
  int untilWatched = 0;  // stop after this many seconds with a receiver connected
  int watched = 0, gone = 0;
  std::vector<float> block;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto value = [&]() -> std::string {
      if (i + 1 >= argc) usage();
      return argv[++i];
    };
    if (a == "--name") {
      name = value();
    } else if (a == "--mode") {
      const std::string m = value();
      if (m != "hx" && m != "full") usage();
      mode = m == "full" ? Mode::Full : Mode::Hx;
    } else if (a == "--codec") {
      const std::string c = value();
      if (c != "hevc" && c != "h264") usage();
      codec = c == "h264" ? Codec::H264 : Codec::Hevc;
    } else if (a == "--quality") {
      const std::string q = value();
      if (q != "low" && q != "medium" && q != "high") usage();
      quality = q == "low" ? Quality::Low : q == "high" ? Quality::High : Quality::Medium;
    } else if (a == "--size") {
      if (std::sscanf(value().c_str(), "%dx%d", &f.width, &f.height) != 2) usage();
    } else if (a == "--fps") {
      f.fpsN = std::atoi(value().c_str());
    } else if (a == "--alpha") {
      f.alpha = true;
    } else if (a == "--seconds") {
      seconds = std::atoi(value().c_str());
    } else if (a == "--tone") {
      tone = true;
    } else if (a == "--tick") {
      tick = true;
    } else if (a == "--until-watched") {
      untilWatched = std::atoi(value().c_str());
    } else if (a == "--gpu") {
      gpu = true;
    } else if (a == "--uyvy") {
      uyvy = true;
    } else {
      usage();
    }
  }
  if (f.fpsN <= 0 || seconds < 0) usage();
#ifndef _WIN32
  if (gpu) usage();
#endif
  if (gpu && f.alpha) usage();  // sendVideoD3D11 takes no alpha
  if (uyvy && (gpu || f.alpha || f.width % 2)) usage();

  try {
    // Sixteen pictures drawn once and looped: drawing 1080p in real time would cost more than sending it.
    std::vector<std::vector<uint8_t>> loop(16);
    for (int i = 0; i < 16; ++i) drawPattern(loop[i], f.width, f.height, i * 4, f.alpha);
    if (tick) loop.emplace_back(static_cast<size_t>(f.width) * f.height * 4, uint8_t{255});  // [16]: the flash
    if (uyvy)
      for (auto& pic : loop) pic = toUyvy(pic, f.width, f.height);

#ifdef _WIN32
    // --gpu: the sixteen pictures as textures on a hardware device, sent from video memory.
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> textures;
    if (gpu) {
      if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr)))
        throw std::runtime_error("no D3D11 hardware device for --gpu");
      D3D11_TEXTURE2D_DESC desc = {};
      desc.Width = static_cast<UINT>(f.width);
      desc.Height = static_cast<UINT>(f.height);
      desc.MipLevels = desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      desc.SampleDesc.Count = 1;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
      for (auto& pic : loop) {
        const D3D11_SUBRESOURCE_DATA init{pic.data(), static_cast<UINT>(f.width * 4), 0};
        if (FAILED(device->CreateTexture2D(&desc, &init, &textures.emplace_back())))
          throw std::runtime_error("cannot create a texture for --gpu");
      }
    }
#endif
    Sender sender(name, mode, quality, codec);
    std::printf("source: %s%s\n", sender.address().c_str(),
                gpu ? "  (from D3D11 textures)" : uyvy ? "  (UYVY from memory, as SDI)" : "  (BGRA from memory)");
#ifdef _WIN32
    timeBeginPeriod(1);  // 1 ms sleeps instead of 15 ms
#endif
    using Clock = std::chrono::steady_clock;
    const int64_t epoch =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count() /
        100;  // wall clock in OMT units, so omthx-recv on this PC can measure delay
    const auto t0 = Clock::now();
    auto lastReport = t0;
    SenderStats last;
    pacing::Slots slots(f.fpsN, seconds);
    pacing::TickStart txTick;
    int64_t lastPaceSkipped = 0;
    for (;;) {
      std::this_thread::sleep_until(t0 + std::chrono::nanoseconds(slots.nextDeadlineNs()));
      const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count();
      const auto slot = slots.advance(elapsed);
      if (slot.action == pacing::Action::End) break;
      if (slot.action == pacing::Action::Wait) continue;
      const auto i = slot.index;
      const int64_t ts = epoch + i * 10'000'000LL / f.fpsN;
      const int64_t first = i * tick::kRate / f.fpsN;
      const size_t pic = tick && txTick.update(i, f.fpsN, first) ? 16 : static_cast<size_t>(i % 16);
#ifdef _WIN32
      if (gpu) {
        sender.sendVideoD3D11(f, textures[pic].Get(), ts);
      } else
#endif
      if (uyvy) {
        sender.sendVideoUyvy(f, loop[pic].data(), f.width * 2, nullptr, 0, false, ts);
      } else {
        sender.sendVideo(f, loop[pic], false, ts);
      }
      if (tone || tick) {  // the same slot and timestamp for both; skipped slots advance the audio sample index too
        const int64_t samples = (i + 1) * tick::kRate / f.fpsN - first;
        const size_t n = samples > 0 ? static_cast<size_t>(samples) : 1;
        block.resize(2 * n);
        for (size_t k = 0; k < n; ++k) {
          const int64_t at = first + static_cast<int64_t>(k);
          const auto tickOffset = txTick.offset(at);
          block[k] = block[n + k] =
              tick ? (tickOffset < tick::kBeepSamples ? tick::beepSample(tickOffset) : 0.0f)
                   : 0.1f * static_cast<float>(std::sin(2 * 3.141592653589793 * 1000 * static_cast<double>(at) / tick::kRate));
        }
        sender.sendAudio(block, tick::kRate, 2, ts);
      }
      const auto now = Clock::now();
      if (now - lastReport >= std::chrono::seconds(1)) {
        const double reportSeconds = std::chrono::duration<double>(now - lastReport).count();
        lastReport = now;
        const SenderStats s = sender.stats();
        const Tally t = sender.tally();
        char rtt[32] = "-";  // no receiver has replied (yet)
        if (s.connections > 0 && s.roundTripMs >= 0) std::snprintf(rtt, sizeof(rtt), "%.1f ms", s.roundTripMs);
        std::printf("%-11s %3llu fps  %7.2f Mbps  encode %5.2f ms  keyframes %llu  dropped %llu  connections %d  "
                    "round trip %s  bitrate %d%%  tally %s%s  source skipped %lld (total %lld)\n",
                    s.encoder.c_str(), static_cast<unsigned long long>(std::llround(
                        (s.framesSent >= last.framesSent ? s.framesSent - last.framesSent : s.framesSent) / reportSeconds)),
                    (s.bytesSent >= last.bytesSent ? s.bytesSent - last.bytesSent : s.bytesSent) * 8 / 1e6 / reportSeconds,
                    s.lastEncodeMs, static_cast<unsigned long long>(s.keyframes),
                    static_cast<unsigned long long>(s.framesDropped), s.connections, rtt, s.bitratePercent,
                    t.program ? "PGM " : "", t.preview ? "PVW" : "",
                    static_cast<long long>(slots.skipped() - lastPaceSkipped), static_cast<long long>(slots.skipped()));
        lastPaceSkipped = slots.skipped();
        if (s.lastFallback != last.lastFallback) std::printf("fallback: %s\n",s.lastFallback.c_str());
        last = s;
        if (s.connections > 0) {
          ++watched;
          gone = 0;
        } else if (watched > 0) {
          ++gone;
        }
        // Watched long enough, or the receiver has left (3 s, so a reconnect does not end the run).
        if (untilWatched > 0 && (watched >= untilWatched || gone >= 3)) break;
      }
    }
    std::printf("source pacing: attempted %lld, skipped %lld (not transport drops)\n",
                static_cast<long long>(slots.attempted()), static_cast<long long>(slots.skipped()));
#ifdef _WIN32
    timeEndPeriod(1);
#endif
  } catch (const std::exception& e) {
    std::fprintf(stderr, "omthx-send: %s\n", e.what());
    return 1;
  }
  return 0;
}