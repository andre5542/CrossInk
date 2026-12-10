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

// KOReader's default OPDS catalogs (plugins/opds.koplugin/main.lua), in its
// order. "Add Server" offers any that are missing; a fresh card starts with
// Project Gutenberg only (the first). Names are the catalogs' own and are not
// translated.
struct OpdsPreset {
  const char* name;
  const char* url;
};
inline constexpr OpdsPreset OPDS_PRESETS[] = {
    // KOReader lists m.gutenberg.org, which redirects every request to www.
    {"Project Gutenberg", "https://www.gutenberg.org/ebooks.opds/"},
    // Serves readers on its user-agent allowlist (KOReader is on it) and
    // Patrons Circle members, who sign in with their email as the username.
    {"Standard Ebooks", "https://standardebooks.org/feeds/opds"},
    // KOReader's http:// address redirects to https.
    {"ManyBooks", "https://manybooks.net/opds/index.php"},
    {"Internet Archive", "https://bookserver.archive.org/"},
    {"Fireside Folio", "https://firesidefolio.com/opds/catalog/v2"},
    {"textos.info (Spanish)", "https://www.textos.info/catalogo.atom"},
    {"Gallica (French)", "https://gallica.bnf.fr/opds"},
};
inline constexpr size_t OPDS_PRESET_COUNT = sizeof(OPDS_PRESETS) / sizeof(OPDS_PRESETS[0]);
// Seeded on a fresh card. Standard Ebooks, ManyBooks, Gallica and Internet
// Archive answer CrossInk with a login page or an error, and the rest are
// rarely wanted, so they are offered by "Add Server" rather than listed.
inline constexpr size_t OPDS_SEEDED_PRESET_COUNT = 1;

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
  void pruneDefaults(bool& changed);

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
