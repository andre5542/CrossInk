#include "BatteryGaugeReadout.h"

#ifndef SIMULATOR
#include <BatteryMonitor.h>
#include <BoardConfig.h>
#include <I2cBusLock.h>
#include <Logging.h>
#include <Wire.h>
#include <soc/soc_caps.h>
#endif

namespace BatteryGaugeReadout {

#ifdef SIMULATOR

bool available() { return true; }

bool read(Reading& out) {
  // Fixed sample values: the simulator has no gauge.
  out = Reading{};
  out.currentKnown = out.averageKnown = out.millivoltsKnown = true;
  out.remainingKnown = out.fullKnown = out.timeToEmptyKnown = true;
  out.currentMa = -7;
  out.averageMa = -9;
  out.millivolts = 3912;
  out.remainingMah = 412;
  out.fullMah = 640;
  out.timeToEmptyMin = 2746;
  return true;
}

#else

namespace {
// BQ27220 standard commands (TI SLUUBD4, Table 2-1). Each is a little-endian
// 16-bit value. Kept here rather than in the SDK so no submodule change is needed.
constexpr uint8_t REG_VOLTAGE = 0x08;             // mV
constexpr uint8_t REG_CURRENT = 0x0C;             // mA, signed, updated every second
constexpr uint8_t REG_REMAINING_CAPACITY = 0x10;  // mAh
constexpr uint8_t REG_FULL_CHARGE_CAPACITY = 0x12;
constexpr uint8_t REG_AVERAGE_CURRENT = 0x14;  // mA, signed
constexpr uint8_t REG_TIME_TO_EMPTY = 0x16;    // minutes; 65535 while not discharging
constexpr uint16_t TIME_TO_EMPTY_NONE = 0xFFFF;

TwoWire& gaugeWire() {
#if SOC_I2C_NUM > 1
  if (BoardConfig::ACTIVE.batteryGauge.i2cBus == 1) return Wire1;
#endif
  return Wire;
}

bool readReg16(const uint8_t addr, const uint8_t reg, uint16_t& out) {
  // RAII guard: holds the shared I2C bus for the whole transfer.
  // cppcheck-suppress unusedVariable
  const freeink::I2cBusLock busLock;
  TwoWire& wire = gaugeWire();
  wire.beginTransmission(addr);
  wire.write(reg);
  if (wire.endTransmission(false) != 0) return false;
  if (wire.requestFrom(addr, static_cast<uint8_t>(2), static_cast<uint8_t>(true)) < 2) return false;
  const uint8_t lo = wire.read();
  const uint8_t hi = wire.read();
  out = static_cast<uint16_t>(lo | (hi << 8));
  return true;
}
}  // namespace

bool available() {
#if FREEINK_BATTERY_I2C_GAUGE
  const auto& gauge = BoardConfig::ACTIVE.batteryGauge;
  return gauge.gaugeAddr != 0 && gauge.gaugeType == BoardConfig::GaugeType::Bq27220;
#else
  return false;
#endif
}

bool read(Reading& out) {
  out = Reading{};
  if (!available()) return false;
  // BatteryMonitor owns the bus setup. One checked percentage read makes sure
  // the gauge's I2C controller has been started before the reads below.
  static const BatteryMonitor battery;
  uint16_t percent = 0;
  if (!battery.readPercentageChecked(percent)) {
    LOG_ERR("BATT", "Fuel gauge did not answer");
    return false;
  }

  const uint8_t addr = BoardConfig::ACTIVE.batteryGauge.gaugeAddr;
  uint16_t raw = 0;
  if ((out.currentKnown = readReg16(addr, REG_CURRENT, raw))) out.currentMa = static_cast<int16_t>(raw);
  if ((out.averageKnown = readReg16(addr, REG_AVERAGE_CURRENT, raw))) out.averageMa = static_cast<int16_t>(raw);
  if ((out.millivoltsKnown = readReg16(addr, REG_VOLTAGE, raw))) out.millivolts = raw;
  if ((out.remainingKnown = readReg16(addr, REG_REMAINING_CAPACITY, raw))) out.remainingMah = raw;
  if ((out.fullKnown = readReg16(addr, REG_FULL_CHARGE_CAPACITY, raw))) out.fullMah = raw;
  if (readReg16(addr, REG_TIME_TO_EMPTY, raw) && raw != TIME_TO_EMPTY_NONE) {
    out.timeToEmptyKnown = true;
    out.timeToEmptyMin = raw;
  }
  const bool any = out.currentKnown || out.averageKnown || out.millivoltsKnown || out.remainingKnown || out.fullKnown;
  if (!any) LOG_ERR("BATT", "Fuel gauge registers could not be read");
  return any;
}

#endif

}  // namespace BatteryGaugeReadout
