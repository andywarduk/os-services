// How long each stage of a frame takes, for the KMS encoders that time their
// frames. With OS_SERVICES_KMS_STAGES=1, the p50 and p95 of each stage go to
// stderr every 5 seconds, in a line that starts with "kms <backend> stages".
// Each mark times the stage that ends there, from the previous mark.

#ifndef KMS_STAGE_TIMER_H
#define KMS_STAGE_TIMER_H

#include <stdio.h>
#include <stdlib.h>

#include <algorithm>
#include <chrono>
#include <vector>

class StageTimer {
 public:
  enum Stage { PACE, GRAB, CURSOR, DRAW, COPY, ENCODE, TOTAL, COUNT };

  explicit StageTimer(const char *backend) : backend(backend) {
    const char *wanted = getenv("OS_SERVICES_KMS_STAGES");
    enabled = wanted && wanted[0] == '1';
    window_started = Clock::now();
  }
  void begin_frame() {
    if (enabled)
      frame_started = last = Clock::now();
  }
  void mark(Stage stage) {
    if (!enabled)
      return;
    auto now = Clock::now();
    samples[stage].push_back(ms(now - last));
    last = now;
  }
  void end_frame() {
    if (!enabled)
      return;
    samples[TOTAL].push_back(ms(Clock::now() - frame_started));
    if (Clock::now() - window_started >= std::chrono::seconds(5))
      report();
  }

 private:
  using Clock = std::chrono::steady_clock;
  static double ms(Clock::duration d) {
    return std::chrono::duration<double, std::milli>(d).count();
  }
  void report() {
    static const char *names[COUNT] = {"pace",  "grab",   "cursor", "draw",
                                       "copy", "encode", "total"};
    double seconds = ms(Clock::now() - window_started) / 1000.0;
    fprintf(stderr, "kms %s stages %.1fs frames=%zu fps=%.1f", backend, seconds,
            samples[TOTAL].size(), double(samples[TOTAL].size()) / seconds);
    for (int stage = 0; stage < COUNT; ++stage) {
      auto &values = samples[stage];
      std::sort(values.begin(), values.end());
      auto at = [&](double q) {
        return values.empty()
                   ? 0.0
                   : values[std::min(values.size() - 1,
                                     size_t(q * double(values.size())))];
      };
      fprintf(stderr, " %s=%.2f/%.2f", names[stage], at(0.5), at(0.95));
      values.clear();
    }
    fprintf(stderr, " (ms p50/p95)\n");
    window_started = Clock::now();
  }

  const char *backend;
  bool enabled = false;
  Clock::time_point window_started, frame_started, last;
  std::vector<double> samples[COUNT];
};

#endif
