#include "KOReaderAuthActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>

#include <algorithm>
#include <cstdio>

#include "KOReaderCredentialStore.h"
#include "KOReaderSyncClient.h"
#include "MappedInputManager.h"
#include "SdCardFontSystem.h"
#include "SilentRestart.h"
#include "activities/network/WifiSelectionActivity.h"
#include "components/TouchHeaderBackButton.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/StatsUploadClient.h"
#include "network/WifiUtils.h"
#include "util/QrUtils.h"

void KOReaderAuthActivity::onWifiSelectionComplete(const bool success) {
  if (!success) {
    {
      RenderLock lock(*this);
      state = FAILED;
      errorMessage = tr(STR_CONNECTION_FAILED);
    }
    requestUpdate();
    return;
  }

  WiFi.setSleep(false);
  LOG_DBG("KOAuth", "WiFi sleep disabled for authentication");

  sdFontSystem.releaseForNetwork(renderer);

  {
    RenderLock lock(*this);
    state = AUTHENTICATING;
    statusMessage = mode == Mode::SIGN_UP ? tr(STR_CREATING_ACCOUNT)
                    : mode == Mode::LINK  ? tr(STR_LINK_REQUESTING)
                                          : tr(STR_AUTHENTICATING);
  }
  if (requestUpdateAndWait() != RequestUpdateResult::Rendered) {
    LOG_ERR("KOSync", "Authentication screen could not be rendered before request");
    requestUpdate(true);
  }

  performAuthentication();
}

void KOReaderAuthActivity::performAuthentication() {
  if (mode == Mode::LINK) {
    startLink();
    return;
  }
  const auto result = mode == Mode::SIGN_UP ? KOReaderSyncClient::createUser() : KOReaderSyncClient::authenticate();
  if (result == KOReaderSyncClient::OK && !KOREADER_STORE.usesCrossPointSyncServer()) {
    // Re-check on every sign-in so a server upgrade or URL change is noticed.
    StatsUploadClient client;
    client.probe(true);  // Credentials were just accepted, so this is the real server.
  }

  {
    RenderLock lock(*this);
    if (result == KOReaderSyncClient::OK) {
      state = SUCCESS;
      statusMessage = mode == Mode::SIGN_UP ? tr(STR_ACCOUNT_CREATED) : tr(STR_AUTH_SUCCESS);
    } else {
      state = FAILED;
      errorMessage =
          result == KOReaderSyncClient::USER_EXISTS ? tr(STR_USERNAME_TAKEN) : KOReaderSyncClient::errorString(result);
    }
  }
  requestUpdate();
}

const char* KOReaderAuthActivity::title() const {
  return mode == Mode::SIGN_UP ? tr(STR_SIGN_UP) : mode == Mode::LINK ? tr(STR_LINK_WITH_CODE) : tr(STR_AUTHENTICATE);
}

void KOReaderAuthActivity::startLink() {
  // Small (a few short strings) and only for this screen; the other modes never allocate it.
  link = makeUniqueNoThrow<StorytellerSync::DeviceLink>();
  auto result = KOReaderSyncClient::LOW_MEMORY;
  if (!link) {
    LOG_ERR("KOAuth", "Cannot allocate the device link");
  } else if (!KOREADER_STORE.isStoryteller()) {
    LOG_ERR("KOAuth", "Linking by code needs a Storyteller server");
    result = KOReaderSyncClient::SERVER_ERROR;
  } else {
    result = StorytellerSync::startDeviceLink(*link);
  }
  {
    RenderLock lock(*this);
    if (result == KOReaderSyncClient::OK) {
      state = WAITING_FOR_LINK;
      linkStartedMs = lastPollMs = millis();
    } else {
      state = FAILED;
      errorMessage =
          result == KOReaderSyncClient::NOT_FOUND ? tr(STR_LINK_UNSUPPORTED) : KOReaderSyncClient::errorString(result);
    }
  }
  requestUpdate();
}

void KOReaderAuthActivity::pollLink() {
  lastPollMs = millis();
  if (lastPollMs - linkStartedMs >= link->expiresInSeconds * 1000UL) {
    {
      RenderLock lock(*this);
      state = FAILED;
      errorMessage = tr(STR_LINK_EXPIRED);
    }
    requestUpdate();
    return;
  }
  KOReaderSyncClient::Error error = KOReaderSyncClient::OK;
  const auto linkState = StorytellerSync::pollDeviceLink(*link, error);
  lastPollMs = millis();
  if (linkState == StorytellerSync::LinkState::PENDING) return;
  if (linkState == StorytellerSync::LinkState::LOST) {
    // A dropped request is not a refusal, but it may have carried the approval.
    LOG_INF("KOAuth", "Link poll got no usable reply; retrying");
    replyMaybeLost = true;
    return;
  }
  if (linkState == StorytellerSync::LinkState::EXPIRED && replyMaybeLost &&
      millis() - linkStartedMs < link->expiresInSeconds * 1000UL) {
    // The code was used up before its time ran out, right after a lost reply:
    // the approval went through but the token never arrived. A code works only
    // once, so ask for a new one instead of calling this one expired.
    if (!relinkedAfterLostReply) {
      LOG_INF("KOAuth", "Approval reply was lost; requesting a new code");
      relinkedAfterLostReply = true;
      replyMaybeLost = false;
      startLink();
      return;
    }
    LOG_ERR("KOAuth", "Approval reply was lost again");
    {
      RenderLock lock(*this);
      state = FAILED;
      errorMessage = tr(STR_LINK_REPLY_LOST);
    }
    requestUpdate();
    return;
  }
  {
    RenderLock lock(*this);
    switch (linkState) {
      case StorytellerSync::LinkState::LINKED: {
        state = SUCCESS;
        const auto& username = KOREADER_STORE.getUsername();
        if (username.empty()) {
          statusMessage = tr(STR_LINKED);
        } else {
          char text[96];
          snprintf(text, sizeof(text), tr(STR_LINKED_AS_FORMAT), username.c_str());
          statusMessage = text;
        }
        break;
      }
      case StorytellerSync::LinkState::DENIED:
        state = FAILED;
        errorMessage = tr(STR_LINK_DENIED);
        break;
      case StorytellerSync::LinkState::EXPIRED:
        state = FAILED;
        errorMessage = tr(STR_LINK_EXPIRED);
        break;
      default:
        state = FAILED;
        errorMessage = KOReaderSyncClient::errorString(error);
        break;
    }
  }
  requestUpdate();
}

void KOReaderAuthActivity::renderLinkCode(int top) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const Rect area{screen.x + metrics.contentSidePadding, screen.y, screen.width - metrics.contentSidePadding * 2,
                  screen.height};
  const int line = renderer.getLineHeight(UI_10_FONT_ID);
  const int gap = metrics.verticalSpacing > 0 ? metrics.verticalSpacing : 8;
  int y = top;
  if (relinkedAfterLostReply) {
    y += UITheme::drawCenteredWrappedText(renderer, area, UI_10_FONT_ID, y, tr(STR_LINK_REPLY_LOST_NEW_CODE), 2, true,
                                          EpdFontFamily::BOLD, 4) +
         gap;
  }
  y += UITheme::drawCenteredWrappedText(renderer, area, UI_10_FONT_ID, y, tr(STR_LINK_OPEN_URL), 3, true,
                                        EpdFontFamily::REGULAR, 4);
  y += UITheme::drawCenteredWrappedText(renderer, area, UI_10_FONT_ID, y, link->verificationUri.c_str(), 2, true,
                                        EpdFontFamily::BOLD, 4) +
       gap;
  y += UITheme::drawCenteredWrappedText(renderer, area, UI_10_FONT_ID, y, tr(STR_LINK_ENTER_CODE), 1);
  renderer.drawCenteredText(UI_12_FONT_ID, y, link->userCode.c_str(), true, EpdFontFamily::BOLD);
  y += renderer.getLineHeight(UI_12_FONT_ID) + gap;

  // The QR code opens the approval page with the code filled in.
  const int bottom = screen.y + screen.height - UITheme::getButtonHintsReserve(renderer) - line - gap;
  const int qrTop = y + line + gap / 2;
  const int qrSize = std::min(area.width, bottom - qrTop);
  constexpr int MIN_QR_SIZE = 120;  // smaller than this is hard to scan off e-ink
  if (qrSize >= MIN_QR_SIZE) {
    renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_LINK_SCAN_QR));
    const std::string& payload =
        link->verificationUriComplete.empty() ? link->verificationUri : link->verificationUriComplete;
    QrUtils::drawQrCode(renderer, Rect{area.x + (area.width - qrSize) / 2, qrTop, qrSize, qrSize}, payload);
    y = qrTop + qrSize + gap;
  }
  renderer.drawCenteredText(UI_10_FONT_ID, y, tr(STR_LINK_WAITING));
}

void KOReaderAuthActivity::onEnter() {
  Activity::onEnter();
  sdFontSystem.releaseLoadedFont(renderer);

  // Check if already connected
  if (hasActiveStationWifiConnection()) {
    onWifiSelectionComplete(true);
    return;
  }

  // Launch WiFi selection
  startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                         [this](const ActivityResult& result) { onWifiSelectionComplete(!result.isCancelled); });
}

void KOReaderAuthActivity::onExit() {
  Activity::onExit();

  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    delay(30);
  }
  // Authentication launches from minimal network boot, so restore the full
  // app state even if setup failed before WiFi was started. Come back to the
  // Sync Server screen it was started from, not Home.
  silentRestartToSyncSettings();
}

void KOReaderAuthActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageHeight = renderer.getScreenHeight();
  const Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);

  const Rect header = TouchHeaderBackButton::headerRect(renderer, mappedInput);
  const bool canGoBack = state == SUCCESS || state == FAILED || state == WAITING_FOR_LINK;
  if (canGoBack && mappedInput.hasTouchHardware()) {
    TouchHeaderBackButton::draw(renderer, header, title(), false);
  } else {
    GUI.drawHeader(renderer, header, title());
  }
  const auto height = renderer.getLineHeight(UI_10_FONT_ID);
  const auto top = (pageHeight - height) / 2;

  if (state == AUTHENTICATING) {
    renderer.drawCenteredText(UI_10_FONT_ID, top, statusMessage.c_str());
  } else if (state == WAITING_FOR_LINK && link) {
    renderLinkCode(header.y + header.height + metrics.verticalSpacing);
  } else if (state == SUCCESS && mode == Mode::LINK) {
    renderer.drawCenteredText(UI_10_FONT_ID, top, statusMessage.c_str(), true, EpdFontFamily::BOLD);
    renderer.drawCenteredText(UI_10_FONT_ID, top + height + 10, tr(STR_SYNC_READY));
  } else if (state == SUCCESS) {
    renderer.drawCenteredText(UI_10_FONT_ID, top,
                              mode == Mode::SIGN_UP ? tr(STR_ACCOUNT_CREATED) : tr(STR_AUTH_SUCCESS), true,
                              EpdFontFamily::BOLD);
    renderer.drawCenteredText(UI_10_FONT_ID, top + height + 10, tr(STR_SYNC_READY));
    // Tell the user up front what this server can receive besides progress.
    const auto support = KOREADER_STORE.getServerSupport();
    if (support != SyncServerSupport::UNKNOWN) {
      const Rect textArea{screen.x + metrics.contentSidePadding, screen.y,
                          screen.width - metrics.contentSidePadding * 2, screen.height};
      UITheme::drawCenteredWrappedText(
          renderer, textArea, UI_10_FONT_ID, top + (height + 10) * 2,
          support == SyncServerSupport::SUPPORTED ? tr(STR_SERVER_EXTRAS_AVAILABLE) : tr(STR_SERVER_PROGRESS_ONLY), 2,
          true, EpdFontFamily::REGULAR, 4);
    }
  } else if (state == FAILED) {
    renderer.drawCenteredText(UI_10_FONT_ID, top, mode == Mode::SIGN_UP ? tr(STR_SIGNUP_FAILED) : tr(STR_AUTH_FAILED),
                              true, EpdFontFamily::BOLD);  // also the link failure heading
    const Rect textArea{screen.x + metrics.contentSidePadding, screen.y, screen.width - metrics.contentSidePadding * 2,
                        screen.height};
    UITheme::drawCenteredWrappedText(renderer, textArea, UI_10_FONT_ID, top + height + 10, errorMessage.c_str(), 3,
                                     true, EpdFontFamily::REGULAR, 4);
  }

  const auto labels = mappedInput.mapLabels(mappedInput.withBackArrow(tr(STR_BACK)), "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(screenTransitionRefresh.modeFor(static_cast<uint8_t>(state)));
}

void KOReaderAuthActivity::loop() {
  if (state == WAITING_FOR_LINK) {
    const Rect header = TouchHeaderBackButton::headerRect(renderer, mappedInput);
    if (TouchHeaderBackButton::wasTapped(mappedInput, header) ||
        mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      finishAfterBackPress();
      return;
    }
    if (millis() - lastPollMs >= link->intervalSeconds * 1000UL) pollLink();
    return;
  }
  if (state == SUCCESS || state == FAILED) {
    const Rect header = TouchHeaderBackButton::headerRect(renderer, mappedInput);
    if (TouchHeaderBackButton::wasTapped(mappedInput, header) ||
        mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      finishAfterBackPress();
      return;
    }

    int x = 0;
    int y = 0;
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || mappedInput.wasScreenTapped(x, y)) {
      finish();
    }
  }
}
