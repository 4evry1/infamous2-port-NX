#pragma once

#include <cstdint>
#include <cstring>
#include "frame_history.h"

namespace rsx::lsfg {

enum class OutputPacingMode { kOff, kAdaptive, kReal };

inline OutputPacingMode ParseOutputPacing(const char* setting, unsigned multiplier) {
  if (setting && std::strcmp(setting, "real") == 0) return OutputPacingMode::kReal;
  if (setting && multiplier == 2 && std::strcmp(setting, "adaptive") == 0)
    return OutputPacingMode::kAdaptive;
  return OutputPacingMode::kOff;
}

// A decision is made before the first wait of a frame. Only a completed
// restore present can arm a later burst. Never shorten an output sequence
// that has already consumed the original waits.
class OutputPacing {
 public:
  static constexpr uint64_t kSlowRestoreNs = 50'000'000;
  static constexpr unsigned kRequiredStalls = 3;
  static constexpr unsigned kDirectFrames = 6;
  struct Counts {
    uint64_t frames = 0, restores = 0, slow = 0, triggers = 0, direct = 0, resumes = 0;
  };

  explicit OutputPacing(OutputPacingMode mode) : mode_(mode) {}
  bool adaptive() const { return mode_ == OutputPacingMode::kAdaptive; }
  bool enabled() const { return mode_ != OutputPacingMode::kOff; }
  const char* name() const { return adaptive() ? "adaptive" : enabled() ? "real" : "off"; }
  const Counts& counts() const { return counts_; }

  bool Begin(uint64_t serial, uint64_t now_ms, bool eligible, bool priority) {
    if (!enabled()) return false;
    const bool continuous = last_serial_ && serial == last_serial_ + 1 &&
                            now_ms >= last_ms_ && now_ms - last_ms_ <= kMaxContinuousIntervalMilliseconds;
    const bool guest = eligible && serial != 0;
    measure_ = adaptive() && guest && !priority;
    if (!continuous || !measure_) remaining_ = streak_ = 0;
    last_serial_ = guest ? serial : 0;
    last_ms_ = now_ms;
    restore_ns_ = kNoRestore;
    direct_ = guest && (mode_ == OutputPacingMode::kReal || remaining_ != 0);
    if (remaining_) --remaining_;
    return direct_;
  }

  // The timed call can be absent, for example after a soft acquire timeout.
  bool MeasureRestore() const { return measure_; }
  void Restored(uint64_t duration_ns) { restore_ns_ = duration_ns; }

  // Report the first transition of each kind, then periodic totals.
  bool Finish(bool success) {
    if (!enabled()) return false;
    bool report = ++counts_.frames % 120 == 0;
    if (!success) {
      remaining_ = streak_ = 0;
      return report;
    }
    if (direct_) {
      ++counts_.direct;
      waiting_for_resume_ = true;
    }
    if (restore_ns_ == kNoRestore) {
      streak_ = 0;
      return report;
    }
    ++counts_.restores;
    if (waiting_for_resume_) {
      waiting_for_resume_ = false;
      if (++counts_.resumes == 1) report = true;
    }
    if (restore_ns_ < kSlowRestoreNs) {
      streak_ = 0;
    } else {
      ++counts_.slow;
      if (++streak_ == kRequiredStalls) {
        streak_ = 0;
        remaining_ = kDirectFrames;
        if (++counts_.triggers == 1) report = true;
      }
    }
    return report;
  }

 private:
  static constexpr uint64_t kNoRestore = UINT64_MAX;
  OutputPacingMode mode_;
  Counts counts_;
  uint64_t last_serial_ = 0, last_ms_ = 0, restore_ns_ = kNoRestore;
  unsigned remaining_ = 0, streak_ = 0;
  bool measure_ = false, direct_ = false, waiting_for_resume_ = false;
};
}  // namespace rsx::lsfg
