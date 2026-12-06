#pragma once
#include <ArduinoJson.h>
#include <PersistableStore.h>

#include <cstdint>
#include <string>
#include <vector>

enum class OpdsFilenameFormat : uint8_t {
  AUTHOR_TITLE = 0,
  TITLE_AUTHOR = 1,
};

const char* opdsFilenameFormatToJson(OpdsFilenameFormat format);
OpdsFilenameFormat opdsFilenameFormatFromJson(const char* value);
// A missing field preserves the caller's current value (older web clients).
bool applyOpdsDownloadFolder(JsonVariantConst object, std::string& folder);

struct OpdsServer {
  std::string name;
  std::string url;
  std::string username;
  std::string password;  // Plaintext in memory; obfuscated with hardware key on disk
  OpdsFilenameFormat filenameFormat = OpdsFilenameFormat::AUTHOR_TITLE;
  std::string downloadFolder;  // Empty: shared default; '/': SD root
  bool useServerFilename = false;
  // Storyteller account linked by code: sent as a bearer token instead of
  // Basic auth. Set only for the Storyteller library; never saved here.
  std::string bearerToken;
};

// Public OPDS catalogs from KOReader's defaults (plugins/opds.koplugin/main.lua)
// that a reader can open without a browser. ManyBooks and Gallica are left
// out: both answer with a Cloudflare browser challenge. Catalogs with `seed`
// are in a fresh card's list; "Add Server" offers any that are missing.
// Names are the catalogs' own and are not translated.
struct OpdsPreset {
  const char* name;
  const char* url;
  bool seed;
};
inline constexpr OpdsPreset OPDS_PRESETS[] = {
    // www directly: m.gutenberg.org redirects every request to www.
    {"Project Gutenberg", "https://www.gutenberg.org/ebooks.opds/", true},
    {"Fireside Folio", "https://firesidefolio.com/opds/catalog/v2", true},
    {"textos.info (Spanish)", "https://www.textos.info/catalogo.atom", true},
    // Answered 503 after 15 s when tested; offered, not added by default.
    {"Internet Archive", "https://bookserver.archive.org/", false},
    // Patrons Circle members only: needs a username and password.
    {"Standard Ebooks", "https://standardebooks.org/feeds/opds", false},
};
inline constexpr size_t OPDS_PRESET_COUNT = sizeof(OPDS_PRESETS) / sizeof(OPDS_PRESETS[0]);

// Missing fields preserve current values; legacy server_filename enables the toggle.
bool applyOpdsFilenameSettings(JsonVariantConst object, OpdsServer& server);

/**
 * Singleton class for storing OPDS server configurations on the SD card.
 * Passwords are XOR-obfuscated with the device's unique hardware MAC address
 * and base64-encoded before writing to JSON.
 */
class OpdsServerStore : public PersistableStore<OpdsServerStore> {
 private:
  std::vector<OpdsServer> servers;
  bool loaded_ = false;

  OpdsServerStore() = default;
  bool migrateFromSettings();
  bool seedDefaults();

  friend class PersistableStore<OpdsServerStore>;

 public:
  static constexpr size_t MAX_SERVERS = 12;

  static const char* getFilePath() { return "/.crosspoint/opds.json"; }
  void toJson(JsonDocument& doc) const;
  bool fromJson(JsonVariantConst doc);
  bool loadFromFile();
  void ensureLoaded() const;
  void release();

  bool addServer(const OpdsServer& server);
  bool updateServer(size_t index, const OpdsServer& server);
  bool removeServer(size_t index);

  const std::vector<OpdsServer>& getServers() const {
    ensureLoaded();
    return servers;
  }
  const OpdsServer* getServer(size_t index) const;
  size_t getCount() const {
    ensureLoaded();
    return servers.size();
  }
  bool hasServers() const {
    ensureLoaded();
    return !servers.empty();
  }
};

#define OPDS_STORE OpdsServerStore::getInstance()
