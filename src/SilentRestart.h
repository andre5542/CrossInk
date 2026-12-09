#pragma once

#include <cstdint>
#include <string>

// ESP.restart() with an RTC_NOINIT flag that survives the reboot, so setup()
// skips the boot splash and routes straight to a destination. Used to clear
// heap fragmentation accumulated during a wifi session.
// False means the restart was suppressed or a checked storage flush failed;
// the caller must remain usable. No destination token is armed on failure.

enum class NetworkBootTarget : uint32_t {
  OTA = 2,
  OPDS = 3,
  KOREADER_SYNC = 4,
  KOREADER_AUTH = 5,
  FILE_TRANSFER = 6,
  MANAGE_FONTS = 7,
  DOWNLOAD_ASSETS = 8,
  PLUGINS = 9,
};

constexpr bool isNetworkBootTargetValue(const uint32_t value) {
  switch (static_cast<NetworkBootTarget>(value)) {
    case NetworkBootTarget::OTA:
    case NetworkBootTarget::OPDS:
    case NetworkBootTarget::KOREADER_SYNC:
    case NetworkBootTarget::KOREADER_AUTH:
    case NetworkBootTarget::FILE_TRANSFER:
    case NetworkBootTarget::MANAGE_FONTS:
    case NetworkBootTarget::DOWNLOAD_ASSETS:
    case NetworkBootTarget::PLUGINS:
      return true;
  }
  return false;
}

static_assert(isNetworkBootTargetValue(static_cast<uint32_t>(NetworkBootTarget::OTA)) &&
                  isNetworkBootTargetValue(static_cast<uint32_t>(NetworkBootTarget::OPDS)) &&
                  isNetworkBootTargetValue(static_cast<uint32_t>(NetworkBootTarget::KOREADER_SYNC)) &&
                  isNetworkBootTargetValue(static_cast<uint32_t>(NetworkBootTarget::KOREADER_AUTH)) &&
                  isNetworkBootTargetValue(static_cast<uint32_t>(NetworkBootTarget::FILE_TRANSFER)) &&
                  isNetworkBootTargetValue(static_cast<uint32_t>(NetworkBootTarget::MANAGE_FONTS)) &&
                  isNetworkBootTargetValue(static_cast<uint32_t>(NetworkBootTarget::DOWNLOAD_ASSETS)) &&
                  isNetworkBootTargetValue(static_cast<uint32_t>(NetworkBootTarget::PLUGINS)),
              "Every network boot target must pass RTC target validation");

// The next silent restart draws no "Loading" popup: the screen still shows
// what was on it before a quiet network step (an automatic sync).
void keepPanelOnNextRestart();
bool silentRestart();                     // home screen
bool silentRestartToSyncSettings();       // Settings > Sync Server
bool silentRestartToLanguageDownloads();  // Settings > Download Languages
// `syncedNotice`: the reader shows "Progress synced" over its first page.
bool silentRestartToReader(bool cleanImageBaseOnEntry = false,
                           bool syncedNotice = false);  // currently-open EPUB (APP_STATE.openEpubPath)
// True once after a restart that asked for the "Progress synced" notice.
bool consumeSyncedNotice();
// Reboots immediately after an activity releases exclusive raw storage.
bool restartToHomeAfterStorageHandoff();
bool silentRestartToNetwork(NetworkBootTarget target, uint32_t payload = 0);
bool silentRestartToManageFonts();

void armSilentRestartReaderPageBuild(const std::string& bookPath, uint16_t spineIndex, uint16_t targetPage,
                                     bool autoPageTurnActive);
bool consumeSilentRestartReaderPageBuild(const std::string& bookPath, uint16_t& spineIndex, uint16_t& targetPage,
                                         bool& autoPageTurnActive);
