#pragma once
#include <chrono>

namespace omthx {
using ReadbackClock = std::chrono::steady_clock;
enum class ReadbackPoll { Ready, Pending, Expired, Failed };

// Poll once even when no time remains, so a zero-timeout call can take a ready picture.
template <class Poll, class Now, class Nap>
ReadbackPoll pollReadback(ReadbackClock::time_point soft, ReadbackClock::time_point deadline,
                          Poll poll, Now now, Nap nap) {
  auto result = poll();
  while (result == ReadbackPoll::Pending) {
    const auto t = now();
    if (t >= deadline) return ReadbackPoll::Expired;
    if (t >= soft) return ReadbackPoll::Pending;
    nap();
    const auto awake = now();
    if (awake >= deadline) return ReadbackPoll::Expired;
    if (awake >= soft) return ReadbackPoll::Pending;
    result = poll();
  }
  return result;
}
}  // namespace omthx

