#include "BatteryCurrentActivity.h"

#include <I18n.h>
#include <Logging.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "MappedInputManager.h"
#include "components/TouchHeaderBackButton.h"
#include "components/UITheme.h"
#include "components/UiAppHelpers.h"

namespace fui = freeink::ui;
namespace {
enum Row { Current, Average, Voltage, Remaining, TimeLeft, Note };
constexpr StrId labels[] = {StrId::STR_BATTERY_CURRENT_NOW,   StrId::STR_BATTERY_CURRENT_AVERAGE,
                            StrId::STR_BATTERY_VOLTAGE,       StrId::STR_BATTERY_CHARGE_LEFT,
                            StrId::STR_BATTERY_TIME_TO_EMPTY, StrId::STR_BATTERY_CURRENT_NOTE_TITLE};
}  // namespace

BatteryCurrentActivity::BatteryCurrentActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : Activity("BatteryCurrent", renderer, mappedInput),
      uiTarget(makeUiTarget(renderer)),
      app(uiTarget, uiTarget.deviceContext()) {}

void BatteryCurrentActivity::onEnter() {
  Activity::onEnter();
  static_assert(sizeof(labels) / sizeof(labels[0]) == ROW_COUNT);
  applySharedUiTheme(app, uiTarget);
  app.setScreen(&BatteryCurrentActivity::screenBuilder, this);
  lastRefreshMs = millis();
  requestUpdate();
}

void BatteryCurrentActivity::loop() {
  RenderLock lock(*this);  // Protect viewport state shared with the render task.
  if (TouchHeaderBackButton::wasTapped(mappedInput, renderer) ||
      mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    finishAfterBackPress();
    return;
  }
  const auto scroll = [this](int delta) {
    const int next = scrollListBy(topIndex, delta, visibleRows, ROW_COUNT);
    if (next != topIndex) {
      topIndex = next;
      requestUpdate();
    }
  };
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
    scroll(swipe == MappedInputManager::SwipeDir::Up ? visibleRows : -visibleRows);
    return;
  }
  buttonNavigator.onNextRelease([&] { scroll(visibleRows); });
  buttonNavigator.onPreviousRelease([&] { scroll(-visibleRows); });

  // Periodic refresh only; this screen does not count as user activity, so the
  // normal auto-sleep timer still applies.
  if (millis() - lastRefreshMs >= REFRESH_INTERVAL_MS) {
    lastRefreshMs = millis();
    requestUpdate();
  }
}

void BatteryCurrentActivity::provideRow(void* user, uint16_t index, fui::ListItem& item) {
  auto& self = *static_cast<BatteryCurrentActivity*>(user);
  const auto& r = self.reading;
  auto* buf = self.valueBuffer;
  const auto size = sizeof(self.valueBuffer);
  item.label = I18N.get(labels[index]);
  item.subtitle = tr(STR_UNAVAILABLE);
  // Negative gauge current is drain; positive means the battery is charging.
  const auto current = [&](const int16_t ma) {
    snprintf(buf, size, ma > 0 ? tr(STR_BATTERY_CHARGING_MA_FORMAT) : tr(STR_BATTERY_DRAIN_MA_FORMAT),
             std::abs(static_cast<int>(ma)));
    item.subtitle = buf;
  };
  switch (index) {
    case Current:
      if (self.readOk && r.currentKnown) current(r.currentMa);
      break;
    case Average:
      if (self.readOk && r.averageKnown) current(r.averageMa);
      break;
    case Voltage:
      if (self.readOk && r.millivoltsKnown) {
        snprintf(buf, size, "%u mV", static_cast<unsigned>(r.millivolts));
        item.subtitle = buf;
      }
      break;
    case Remaining:
      if (self.readOk && r.remainingKnown && r.fullKnown) {
        snprintf(buf, size, "%u / %u mAh", static_cast<unsigned>(r.remainingMah), static_cast<unsigned>(r.fullMah));
        item.subtitle = buf;
      } else if (self.readOk && r.remainingKnown) {
        snprintf(buf, size, "%u mAh", static_cast<unsigned>(r.remainingMah));
        item.subtitle = buf;
      }
      break;
    case TimeLeft:
      if (self.readOk && r.timeToEmptyKnown) {
        snprintf(buf, size, tr(STR_BATTERY_HOURS_MINUTES_FORMAT), static_cast<unsigned>(r.timeToEmptyMin / 60),
                 static_cast<unsigned>(r.timeToEmptyMin % 60));
        item.subtitle = buf;
      } else if (self.readOk) {
        item.subtitle = tr(STR_BATTERY_NOT_DISCHARGING);
      }
      break;
    case Note:
      item.subtitle = tr(STR_BATTERY_CURRENT_NOTE);
      break;
  }
}

void BatteryCurrentActivity::screenBuilder(UiApp::ScreenType& screen, void* user) {
  auto& self = *static_cast<BatteryCurrentActivity*>(user);
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect header = TouchHeaderBackButton::headerRect(self.renderer, self.mappedInput);
  const auto safe = screen.frame().safeRect();
  const Rect hints =
      UITheme::getInstance().getScreenSafeArea(self.renderer, !self.mappedInput.hasTouchHardware(), false);
  const int contentTop = std::max({static_cast<int>(safe.y), header.y + header.height, hints.y});
  screen.setContentMargin(fui::Insets{static_cast<int16_t>(contentTop - safe.y),
                                      static_cast<int16_t>(std::max<int>(0, safe.right() - (hints.x + hints.width))),
                                      static_cast<int16_t>(std::max<int>(0, safe.bottom() - (hints.y + hints.height))),
                                      static_cast<int16_t>(std::max<int>(0, hints.x - safe.x))});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));
  fui::ListProps props;
  props.count = ROW_COUNT;
  props.rowProvider = &BatteryCurrentActivity::provideRow;
  props.rowProviderCtx = &self;
  props.inputMask = fui::InputNone;
  props.labelText = screen.theme().bodyText;
  props.labelText.bold = true;
  props.labelText.maxLines = 1;
  props.subtitleText = screen.theme().smallText;
  props.subtitleText.bold = false;
  props.subtitleText.maxLines = 2;
  props.rowPaddingY = screen.theme().spaceSm;
  props.rowHeight = std::max<int>(uiListRowHeight(screen.theme(), UiListRowType::WithSubtitle),
                                  self.uiTarget.lineHeight(props.labelText.font) +
                                      self.uiTarget.lineHeight(props.subtitleText.font) * 2 + props.rowPaddingY * 2);
  self.visibleRows =
      std::max<int>(1, configureUiList(props, screen.theme(), screen.body(), UiListRowType::WithSubtitle));
  self.topIndex = scrollListBy(self.topIndex, 0, self.visibleRows, ROW_COUNT);
  props.topIndex = self.topIndex;
  screen.list(props);
}

void BatteryCurrentActivity::render(RenderLock&&) {
  // Read on the render task, where the status bars already read the gauge, so
  // the two never share the I2C bus at the same moment.
  readOk = BatteryGaugeReadout::read(reading);
  if (readOk && reading.currentKnown) {
    LOG_DBG("BATT", "Gauge: now=%d mA avg=%d mA %u mV %u/%u mAh", reading.currentMa, reading.averageMa,
            static_cast<unsigned>(reading.millivolts), static_cast<unsigned>(reading.remainingMah),
            static_cast<unsigned>(reading.fullMah));
  }
  renderer.clearScreen();
  const Rect header = TouchHeaderBackButton::headerRect(renderer, mappedInput);
  if (mappedInput.hasTouchHardware())
    TouchHeaderBackButton::draw(renderer, uiTarget, header, tr(STR_BATTERY_CURRENT), false);
  else
    GUI.drawHeader(renderer, header, tr(STR_BATTERY_CURRENT));
  renderUiApp(app, uiTarget);
  const auto hintLabels =
      mappedInput.mapLabels(mappedInput.withBackArrow(tr(STR_BACK)), "", tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, hintLabels.btn1, hintLabels.btn2, hintLabels.btn3, hintLabels.btn4);
  renderer.displayBuffer();
}
