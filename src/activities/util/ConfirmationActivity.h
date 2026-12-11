#pragma once
#include <I18n.h>

#include <functional>
#include <string>

#include "activities/Activity.h"
#include "components/OptionPopup.h"

class ConfirmationActivity : public Activity {
 private:
  std::string popupTitle;
  OptionPopup confirmPopup;
  std::string customCancelLabel, customConfirmLabel;
  bool ignoreConfirmRelease = false;
  bool overrideDisabledReaderTouchscreen = false;
  StrId cancelLabel = StrId::STR_CANCEL;
  StrId confirmLabel = StrId::STR_CONFIRM;
  bool singleOption = false;

 public:
  ConfirmationActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const std::string& heading,
                       const std::string& body, bool ignoreInitialConfirmRelease = false,
                       bool overrideDisabledReaderTouchscreen = false);

  // Replaces the Cancel / Confirm option labels. Call before the activity starts.
  void setOptionLabels(StrId cancel, StrId confirm) {
    cancelLabel = cancel;
    confirmLabel = confirm;
  }

  void setOptionLabels(const std::string& cancel, const std::string& confirm) {
    customCancelLabel = cancel;
    customConfirmLabel = confirm;
  }

  // A notice: one button (OK by default) that closes it. The result is not
  // cancelled whether it is pressed or the popup is dismissed.
  void setSingleOption(StrId label = StrId::STR_OK) {
    singleOption = true;
    confirmLabel = label;
  }

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&& lock) override;
  bool allowPowerAsConfirmInReaderMode() const override { return true; }
};
