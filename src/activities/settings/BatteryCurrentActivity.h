#pragma once

#include <FreeInkApp.h>
#include <FreeInkUIGfxRenderer.h>

#include "activities/Activity.h"
#include "util/BatteryGaugeReadout.h"
#include "util/ButtonNavigator.h"

// System > Advanced > Battery Current: live readings from the fuel gauge, so
// battery drain can be measured on the device itself. Refreshes every few
// seconds while open; nothing is stored.
class BatteryCurrentActivity final : public Activity {
 public:
  BatteryCurrentActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);
  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;
#ifdef SIMULATOR
  const BatteryGaugeReadout::Reading& simulatorReading() const { return reading; }
  bool simulatorReadOk() const { return readOk; }
  static constexpr int simulatorRowCount() { return ROW_COUNT; }
#endif

  // Long enough for the gauge's one-second current update to settle after the
  // previous refresh, short enough to follow a change while watching.
  static constexpr unsigned long REFRESH_INTERVAL_MS = 5000;

 private:
  static constexpr int ROW_COUNT = 6;
  using UiApp = freeink::ui::FreeInkApp<1, 1>;
  ButtonNavigator buttonNavigator;
  freeink::ui::GfxRendererTarget uiTarget;
  UiApp app;
  BatteryGaugeReadout::Reading reading;
  bool readOk = false;
  unsigned long lastRefreshMs = 0;
  // Reused by the render-only row provider; no strings per row or frame.
  char valueBuffer[48]{};
  int topIndex = 0;
  int visibleRows = 1;
  static void screenBuilder(UiApp::ScreenType& screen, void* user);
  static void provideRow(void* user, uint16_t index, freeink::ui::ListItem& item);
};
