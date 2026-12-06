#include "OpdsServerStore.h"

#include <HalStorage.h>
#include <Logging.h>
#include <ObfuscationUtils.h>

#include <algorithm>
#include <cstring>
#include <utility>

#include "CrossPointSettings.h"
#include "util/OpdsDownloadFolder.h"

namespace {
constexpr char FILENAME_FORMAT_AUTHOR_TITLE[] = "author_title";
constexpr char FILENAME_FORMAT_TITLE_AUTHOR[] = "title_author";
constexpr char FILENAME_FORMAT_SERVER[] = "server_filename";

// Version 2 (\"catalogs\": 2): every KOReader catalog is in OPDS_PRESETS.
// A card seeded by version 1 had ManyBooks, Gallica and Standard Ebooks
// removed by the build that followed it; they are offered back once.
constexpr int CATALOGS_VERSION = 2;

// Addresses an earlier build wrote for a preset. Matching one marks the card
// as seeded with defaults, and the address moves to the current one.
struct EarlierPreset {
  const char* name;
  const char* url;
  const char* current;  // null: the URL is already current
};
constexpr EarlierPreset EARLIER_PRESETS[] = {
    {"Project Gutenberg", "https://m.gutenberg.org/ebooks.opds/?format=opds", "https://www.gutenberg.org/ebooks.opds/"},
    {"ManyBooks", "http://manybooks.net/opds/index.php", "https://manybooks.net/opds/index.php"},
};

bool isDefaultCatalog(const OpdsServer& server) {
  for (const auto& preset : OPDS_PRESETS)
    if (server.name == preset.name && server.url == preset.url) return true;
  return false;
}

// Moves an earlier preset address to the current one. Entries with a login
// are the user's own and stay as they are.
void updateEarlierPreset(OpdsServer& server, bool& changed) {
  if (!server.username.empty() || !server.password.empty()) return;
  for (const auto& earlier : EARLIER_PRESETS) {
    if (server.name != earlier.name || server.url != earlier.url || !earlier.current) continue;
    server.url = earlier.current;
    changed = true;
    return;
  }
}
}  // namespace

const char* opdsFilenameFormatToJson(const OpdsFilenameFormat format) {
  switch (format) {
    case OpdsFilenameFormat::TITLE_AUTHOR:
      return FILENAME_FORMAT_TITLE_AUTHOR;
    case OpdsFilenameFormat::AUTHOR_TITLE:
    default:
      return FILENAME_FORMAT_AUTHOR_TITLE;
  }
}

OpdsFilenameFormat opdsFilenameFormatFromJson(const char* value) {
  if (value && strcmp(value, FILENAME_FORMAT_TITLE_AUTHOR) == 0) {
    return OpdsFilenameFormat::TITLE_AUTHOR;
  }
  return OpdsFilenameFormat::AUTHOR_TITLE;
}

bool applyOpdsFilenameSettings(JsonVariantConst object, OpdsServer& server) {
  const auto useServerFilename = object["useServerFilename"];
  if (!useServerFilename.isUnbound() && !useServerFilename.is<bool>()) return false;
  if (const char* format = object["filenameFormat"]) {
    server.filenameFormat = opdsFilenameFormatFromJson(format);
    if (useServerFilename.isUnbound() && strcmp(format, FILENAME_FORMAT_SERVER) == 0) {
      server.useServerFilename = true;
    }
  }
  if (!useServerFilename.isUnbound()) server.useServerFilename = useServerFilename.as<bool>();
  return true;
}

bool applyOpdsDownloadFolder(JsonVariantConst object, std::string& folder) {
  const auto value = object["downloadFolder"];
  if (value.isUnbound()) return true;
  if (!value.is<const char*>()) return false;
  const auto input = value.as<JsonString>();
  return OpdsDownloadFolder::normalize(std::string_view(input.c_str(), input.size()), folder);
}

void OpdsServerStore::toJson(JsonDocument& doc) const {
  doc["catalogs"] = CATALOGS_VERSION;
  JsonArray arr = doc["servers"].to<JsonArray>();
  for (const auto& server : servers) {
    JsonObject obj = arr.add<JsonObject>();
    obj["name"] = server.name;
    obj["url"] = server.url;
    obj["username"] = server.username;
    obj["password_obf"] = obfuscation::obfuscateToBase64(server.password);
    obj["filenameFormat"] = opdsFilenameFormatToJson(server.filenameFormat);
    obj["useServerFilename"] = server.useServerFilename;
    obj["downloadFolder"] = server.downloadFolder;
  }
}

bool OpdsServerStore::fromJson(JsonVariantConst doc) {
  // Tolerate a missing/invalid 'servers' key (a null array iterates zero
  // times). Reject invalid folder overrides rather than silently rerouting.
  servers.clear();
  JsonArrayConst arr = doc["servers"].as<JsonArrayConst>();
  servers.reserve(std::min(arr.size(), MAX_SERVERS));
  bool needsResave = false;

  for (JsonObjectConst obj : arr) {
    if (servers.size() >= OpdsServerStore::MAX_SERVERS) break;
    OpdsServer server;
    server.name = obj["name"] | "";
    server.url = obj["url"] | "";
    server.username = obj["username"] | "";
    if (!applyOpdsFilenameSettings(obj, server)) {
      LOG_ERR("OPS", "Invalid OPDS server filename option");
      servers.clear();
      return false;
    }
    if (!applyOpdsDownloadFolder(obj, server.downloadFolder)) {
      LOG_ERR("OPS", "Invalid OPDS download folder");
      servers.clear();
      return false;
    }
    obfuscation::DecodeStatus status = obfuscation::DecodeStatus::INVALID;
    server.password = obfuscation::deobfuscateFromBase64(obj["password_obf"] | "", &status);
    if (status == obfuscation::DecodeStatus::LEGACY && !server.password.empty()) {
      needsResave = true;
    }
    if (status == obfuscation::DecodeStatus::INVALID || status == obfuscation::DecodeStatus::EMPTY ||
        server.password.empty()) {
      server.password = obj["password"] | "";
      if (!server.password.empty()) needsResave = true;
    }
    if (status == obfuscation::DecodeStatus::INVALID && server.password.empty()) {
      LOG_ERR("OPS", "Ignoring unreadable password for OPDS server: %s", server.name.c_str());
    }
    updateEarlierPreset(server, needsResave);
    servers.push_back(std::move(server));
  }

  if ((doc["catalogs"] | 0) < CATALOGS_VERSION) {
    restoreDefaults(needsResave);
    needsResave = true;  // record the version so this runs once
  }

  if (needsResave) {
    LOG_DBG("OPS", "Resaving OPDS servers");
    requestResave();
  }

  return true;
}

bool OpdsServerStore::loadFromFile() {
  servers.clear();
  loaded_ = true;
  if (PersistableStore<OpdsServerStore>::loadFromFile()) {
    return true;
  }
  if (hasStoreFile(getFilePath())) {
    return false;
  }

  if (migrateFromSettings()) {
    LOG_DBG("OPS", "Migrated legacy OPDS settings");
    return true;
  }

  // First run: start with KOReader's catalogs, as KOReader does. Once
  // opds.json exists (even with every server removed) this never runs again.
  return seedDefaults();
}

// A card whose list still holds one of the catalogs a fresh card starts with
// was seeded by an earlier build: add back the catalogs it is missing. A card
// that only holds the user's own servers is left alone.
void OpdsServerStore::restoreDefaults(bool& changed) {
  if (std::none_of(servers.begin(), servers.end(), isDefaultCatalog)) return;
  for (const auto& preset : OPDS_PRESETS) {
    if (servers.size() >= MAX_SERVERS) break;
    const bool present = std::any_of(servers.begin(), servers.end(),
                                     [&preset](const OpdsServer& server) { return server.url == preset.url; });
    if (present) continue;
    OpdsServer server;
    server.name = preset.name;
    server.url = preset.url;
    servers.push_back(std::move(server));
    changed = true;
    LOG_INF("OPS", "Restored default catalog: %s", preset.name);
  }
}

bool OpdsServerStore::seedDefaults() {
  servers.reserve(OPDS_PRESET_COUNT);
  for (const auto& preset : OPDS_PRESETS) {
    OpdsServer server;
    server.name = preset.name;
    server.url = preset.url;
    servers.push_back(std::move(server));
  }
  if (saveToFile()) {
    LOG_INF("OPS", "Added %zu default OPDS catalogs", servers.size());
    return true;
  }
  LOG_ERR("OPS", "Cannot save default OPDS catalogs");
  servers.clear();
  return false;
}

void OpdsServerStore::ensureLoaded() const {
  if (loaded_) return;
  const_cast<OpdsServerStore*>(this)->loadFromFile();
}

void OpdsServerStore::release() {
  std::vector<OpdsServer>().swap(servers);
  loaded_ = false;
}

bool OpdsServerStore::migrateFromSettings() {
  if (strlen(SETTINGS.opdsServerUrl) == 0) {
    return false;
  }

  OpdsServer server;
  server.name = "OPDS Server";
  server.url = SETTINGS.opdsServerUrl;
  server.username = SETTINGS.opdsUsername;
  server.password = SETTINGS.opdsPassword;
  servers.push_back(std::move(server));

  if (saveToFile()) {
    // Clear legacy fields so migration won't run again on next boot.
    SETTINGS.opdsServerUrl[0] = '\0';
    SETTINGS.opdsUsername[0] = '\0';
    SETTINGS.opdsPassword[0] = '\0';
    SETTINGS.saveToFile();
    LOG_DBG("OPS", "Migrated single-server OPDS config to opds.json");
    return true;
  }

  // Save failed; roll back in-memory state so callers don't see a partial migration.
  servers.clear();
  return false;
}

bool OpdsServerStore::addServer(const OpdsServer& server) {
  ensureLoaded();
  if (servers.size() >= MAX_SERVERS) {
    LOG_DBG("OPS", "Cannot add more servers, limit of %zu reached", MAX_SERVERS);
    return false;
  }

  servers.push_back(server);
  if (!OpdsDownloadFolder::normalize(servers.back().downloadFolder, servers.back().downloadFolder)) {
    LOG_ERR("OPS", "Invalid OPDS download folder");
    servers.pop_back();
    return false;
  }
  if (saveToFile()) return true;
  servers.pop_back();
  return false;
}

bool OpdsServerStore::updateServer(size_t index, const OpdsServer& server) {
  ensureLoaded();
  if (index >= servers.size()) {
    return false;
  }

  OpdsServer replacement = server;
  if (!OpdsDownloadFolder::normalize(replacement.downloadFolder, replacement.downloadFolder)) {
    LOG_ERR("OPS", "Invalid OPDS download folder");
    return false;
  }
  std::swap(servers[index], replacement);
  if (saveToFile()) return true;
  std::swap(servers[index], replacement);
  return false;
}

bool OpdsServerStore::removeServer(size_t index) {
  ensureLoaded();
  if (index >= servers.size()) {
    return false;
  }

  servers.erase(servers.begin() + static_cast<ptrdiff_t>(index));
  return saveToFile();
}

const OpdsServer* OpdsServerStore::getServer(size_t index) const {
  ensureLoaded();
  if (index >= servers.size()) {
    return nullptr;
  }
  return &servers[index];
}
