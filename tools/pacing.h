// Wall-clock slot selection for the synthetic CLI, not a transport or application frame-drop policy.
#pragma once
#include <cstdint>

namespace omthx::pacing {

inline constexpr int64_t kNsPerSecond = 1'000'000'000;

enum class Action { Wait, Send, End };
struct Slot { Action action; int64_t index; };

class Slots {
 public:
  // fps is the positive integer --fps argument; duration is zero for unlimited.
  Slots(int fps, int durationSeconds) : fps_(fps),
      end_(durationSeconds > 0 ? static_cast<int64_t>(durationSeconds) * fps : -1) {}

  int64_t nextDeadlineNs() const {
    // Use the first representable nanosecond in this slot, not a rounded-down boundary.
    return next_ / fps_ * kNsPerSecond + (next_ % fps_ * kNsPerSecond + fps_ - 1) / fps_;
  }

  Slot advance(int64_t elapsedNs) {
    if (elapsedNs < 0) return {Action::Wait, next_};
    const auto latest = elapsedNs / kNsPerSecond * fps_ + elapsedNs % kNsPerSecond * fps_ / kNsPerSecond;
    if (end_ >= 0 && latest >= end_) {
      missed_ += end_ - next_;
      next_ = end_;
      return {Action::End, end_};
    }
    if (latest < next_) return {Action::Wait, next_};
    missed_ += latest - next_;
    next_ = latest + 1;
    ++sent_;
    return {Action::Send, latest};
  }

  int64_t skipped() const { return missed_; }
  int64_t attempted() const { return sent_; }

 private:
  int64_t fps_, end_;
  int64_t next_ = 0, missed_ = 0, sent_ = 0;
};

// If overload skips the usual boundary slot, flash and beep start together on the first delivered
// slot of that second. Never replay ticks from whole seconds that elapsed during a stall.
class TickStart {
 public:
  bool update(int64_t slot, int fps, int64_t sample) {
    const auto second = slot / fps;
    if (second == second_) return false;
    second_ = second;
    sample_ = sample;
    return true;
  }
  int64_t offset(int64_t sample) const { return sample_ < 0 ? -1 : sample - sample_; }

 private:
  int64_t second_ = -1, sample_ = -1;
};

} // namespace omthx::pacing
