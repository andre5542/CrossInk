#pragma once

#ifndef SIMULATOR
#include "esp_wifi.h"
#endif

#include <atomic>

// Keeps Wi-Fi modem sleep off while any guard is alive. Guards can overlap
// across tasks (a background book download and a catalog page or cover), so
// they are counted: the first one saves the mode and turns sleep off, and only
// the last one restores it. Restoring per guard let a short cover request turn
// modem sleep back on in the middle of a book download, which slows a
// transfer to a crawl.
class WifiPowerSaveGuard final {
 public:
#ifndef SIMULATOR
  WifiPowerSaveGuard() {
    if (holders().fetch_add(1) == 0) {
      wifi_ps_type_t previous = WIFI_PS_MIN_MODEM;
      restore() = esp_wifi_get_ps(&previous) == ESP_OK;
      previousMode() = previous;
    }
    esp_wifi_set_ps(WIFI_PS_NONE);
  }

  ~WifiPowerSaveGuard() {
    if (holders().fetch_sub(1) == 1 && restore()) {
      esp_wifi_set_ps(previousMode());
    }
  }
#else
  WifiPowerSaveGuard() = default;
  ~WifiPowerSaveGuard() = default;
#endif

  WifiPowerSaveGuard(const WifiPowerSaveGuard&) = delete;
  WifiPowerSaveGuard& operator=(const WifiPowerSaveGuard&) = delete;

#ifndef SIMULATOR
 private:
  static std::atomic<int>& holders() {
    static std::atomic<int> count{0};
    return count;
  }
  static wifi_ps_type_t& previousMode() {
    static wifi_ps_type_t mode = WIFI_PS_MIN_MODEM;
    return mode;
  }
  static bool& restore() {
    static bool value = false;
    return value;
  }
#endif
};
