#pragma once

#include <cstdint>

// Live readings from a BQ27220 fuel gauge (X3, and the S3 boards that carry
// one), for the Battery Current screen in System > Advanced.
//
// The SDK's BatteryMonitor reads only percentage, voltage and the sign of the
// current, so this reads the remaining standard registers itself. It lives in
// src/ rather than lib/hal because simulator builds ignore lib/hal; there it
// returns fixed sample values so the screen can be exercised.
//
// Every field is optional: a failed I2C read leaves its Known flag false
// rather than reporting a plausible zero.
namespace BatteryGaugeReadout {

struct Reading {
  bool currentKnown = false;
  bool averageKnown = false;
  bool millivoltsKnown = false;
  bool remainingKnown = false;
  bool fullKnown = false;
  bool timeToEmptyKnown = false;
  int16_t currentMa = 0;  // Instantaneous, updated by the gauge every second. Negative = discharging.
  int16_t averageMa = 0;  // Gauge's own filtered average. Negative = discharging.
  uint16_t millivolts = 0;
  uint16_t remainingMah = 0;
  uint16_t fullMah = 0;
  uint16_t timeToEmptyMin = 0;  // Only known while discharging.
};

// True when the active board has a BQ27220 to read.
bool available();

// One pass over the gauge registers (six short I2C reads). Returns false when
// no field could be read.
bool read(Reading& out);

}  // namespace BatteryGaugeReadout
