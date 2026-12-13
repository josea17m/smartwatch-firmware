#pragma once
// Software step counter. The board's QMI8658C (revision 0x7C) never moves its hardware step counter, so steps are
// counted here from the accelerometer magnitude. Samples arrive at an irregular rate (~25 Hz while the IMU reports
// motion, since the CPU then naps 35 ms), so every filter works on real time, not on sample counts.
//
// |a| is smoothed (tau 40 ms) and compared with a slow baseline (tau 0.6 s, ~1 g). One step = the signal rises
// more than STEP_HI above the baseline and then falls more than STEP_LO below it. Steps must be 0.28-2 s apart;
// the first STEP_ENTRY steps of a walk are held back and only counted once the walk is confirmed, so waving the
// arm or a few taps do not add steps (same idea as the QMI8658's own ped_time_cnt_entry).
#include <math.h>
#include <stdint.h>

struct StepCounter {
  static constexpr float STEP_HI = 0.05f, STEP_LO = 0.035f;   // g
  static constexpr uint32_t MIN_GAP_MS = 280, MAX_GAP_MS = 2000, RESYNC_MS = 500;
  static constexpr uint8_t STEP_ENTRY = 6;

  uint32_t total = 0;      // confirmed steps since boot
  float smooth = 1, base = 1;
  bool armed = false;      // went above base + STEP_HI, waiting for the fall
  bool walking = false;
  uint8_t pending = 0;
  uint32_t lastMs = 0, lastStepMs = 0;

  void feed(uint32_t t, float mag) {
    const uint32_t dt = t - lastMs;
    if (!lastMs || dt > RESYNC_MS) {   // first sample or a gap: restart the filters on this sample
      smooth = base = mag;
      armed = false;
      lastMs = t;
      return;
    }
    lastMs = t;
    smooth += (1 - expf(-(float)dt / 40.0f)) * (mag - smooth);
    base += (1 - expf(-(float)dt / 600.0f)) * (mag - base);
    const float d = smooth - base;
    if (!armed) {
      if (d > STEP_HI) armed = true;
      return;
    }
    if (d > -STEP_LO) return;
    armed = false;
    step(t);
  }

  void step(uint32_t t) {
    const uint32_t gap = t - lastStepMs;
    if (lastStepMs && gap < MIN_GAP_MS) return;   // too soon: the same step bouncing
    if (!lastStepMs || gap > MAX_GAP_MS) {         // first step of a new walk
      walking = false;
      pending = 1;
    } else if (!walking) {
      if (++pending >= STEP_ENTRY) { walking = true; total += pending; pending = 0; }
    } else {
      total++;
    }
    lastStepMs = t;
  }
};
