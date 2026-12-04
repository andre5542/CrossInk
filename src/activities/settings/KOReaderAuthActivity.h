#pragma once

#include <functional>
#include <memory>

#include "StorytellerSync.h"
#include "activities/Activity.h"
#include "activities/ScreenTransitionRefresh.h"

/**
 * Activity for testing KOReader credentials, or — in sign-up mode — creating a
 * new account on the sync server with the entered username/password, or — in
 * link mode — linking a Storyteller account by code (device flow).
 * Connects to WiFi, then authenticates, registers or shows the link code.
 */
class KOReaderAuthActivity final : public Activity {
 public:
  // Values are the KOREADER_AUTH network boot payload.
  enum class Mode { AUTHENTICATE = 0, SIGN_UP = 1, LINK = 2 };

  explicit KOReaderAuthActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, Mode mode = Mode::AUTHENTICATE)
      : Activity("KOReaderAuth", renderer, mappedInput), mode(mode) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override {
    return state == CONNECTING || state == AUTHENTICATING || state == WAITING_FOR_LINK;
  }

 private:
  enum State { WIFI_SELECTION, CONNECTING, AUTHENTICATING, WAITING_FOR_LINK, SUCCESS, FAILED };

  Mode mode = Mode::AUTHENTICATE;
  State state = WIFI_SELECTION;
  ScreenTransitionRefresh screenTransitionRefresh;
  std::string statusMessage;
  std::string errorMessage;

  // Link mode: the code on screen, polled every link->intervalSeconds.
  // Heap-held so the other modes do not carry its strings.
  std::unique_ptr<StorytellerSync::DeviceLink> link;
  unsigned long linkStartedMs = 0;
  unsigned long lastPollMs = 0;
  // A poll got no usable reply, so the server may have approved the code and
  // used it up without the token reaching the reader.
  bool replyMaybeLost = false;
  // A new code was requested after a lost approval; shown above the code.
  bool relinkedAfterLostReply = false;

  void onWifiSelectionComplete(bool success);
  void performAuthentication();
  void startLink();
  void pollLink();
  void renderLinkCode(int top);
  const char* title() const;
};
