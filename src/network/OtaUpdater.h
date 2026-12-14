#pragma once

#include <atomic>
#include <string>

// Fork: OTA follows andre5542/crossInk-storyteller. GitHub's /releases/latest skips
// pre-releases, so .github/workflows/storyteller-firmware.yml publishes each
// main build as a full release tagged v<base>.<run>, with firmware-<device>.bin
// assets. Kept in the header so the simulator's OTA check uses the same URL.
#ifndef CROSSINK_OTA_RELEASE_URL
#define CROSSINK_OTA_RELEASE_URL "https://api.github.com/repos/andre5542/crossInk-storyteller/releases/latest"
#endif
// Nightly channel: the newest release, pre-releases included. GitHub does not
// list releases by version (a promoted Latest release can come before newer
// pre-releases), so fetch a page and let ReleaseJsonParser keep the highest
// version. The workflow keeps 5 releases (KEEP_RELEASES), so 10 covers them.
#ifndef CROSSINK_OTA_NIGHTLY_RELEASE_URL
#define CROSSINK_OTA_NIGHTLY_RELEASE_URL \
  "https://api.github.com/repos/andre5542/crossInk-storyteller/releases?per_page=10"
#endif

class OtaUpdater {
  bool updateAvailable = false;
  std::string latestVersion;
  std::string otaUrl;
  std::string otaSha256;
  size_t otaSize = 0;
  size_t processedSize = 0;
  size_t totalSize = 0;

 public:
  using ProgressCallback = void (*)(void* ctx);

  enum OtaUpdaterError {
    OK = 0,
    NO_UPDATE,
    HTTP_ERROR,
    JSON_PARSE_ERROR,
    UPDATE_OLDER_ERROR,
    INTERNAL_UPDATE_ERROR,
    OOM_ERROR,
    CANCELLED_ERROR,
    HASH_MISMATCH_ERROR,
    WRONG_DEVICE_ERROR,
    SD_CARD_FULL_ERROR,
  };

  size_t getOtaSize() const { return otaSize; }

  // Progress work covers both staging and flashing so it never moves backwards.
  size_t getProcessedSize() const { return processedSize; }

  size_t getTotalSize() const { return totalSize; }

  OtaUpdater() = default;
  bool isUpdateNewer() const;
  const std::string& getLatestVersion() const;
  OtaUpdaterError checkForUpdate();
  OtaUpdaterError installUpdate(ProgressCallback onProgress = nullptr, void* ctx = nullptr,
                                std::atomic<bool>* cancelRequested = nullptr);
};
