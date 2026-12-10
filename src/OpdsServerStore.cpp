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

// Version 3 (\"catalogs\": 3): only Project Gutenberg is listed by default.
// A card from an earlier version loses the other KOReader catalogs once,
// unless the reader signed in to one or changed its address.
constexpr int CATALOGS_VERSION = 3;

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
    pruneDefaults(needsResave);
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
void OpdsServerStore::pruneDefaults(bool& changed) {
  const auto unseeded = [](const OpdsServer& server) {
    if (!server.username.empty() || !server.password.empty()) return false;  // the reader's own login
    for (size_t i = OPDS_SEEDED_PRESET_COUNT; i < OPDS_PRESET_COUNT; ++i) {
      if (server.name == OPDS_PRESETS[i].name && server.url == OPDS_PRESETS[i].url) return true;
    }
    return false;
  };
  const auto before = servers.size();
  servers.erase(std::remove_if(servers.begin(), servers.end(), unseeded), servers.end());
  if (servers.size() != before) {
    LOG_INF("OPS", "Removed %zu default catalogs", before - servers.size());
    changed = true;
  }
}

bool OpdsServerStore::seedDefaults() {
  servers.reserve(OPDS_SEEDED_PRESET_COUNT);
  for (size_t i = 0; i < OPDS_SEEDED_PRESET_COUNT; ++i) {
    OpdsServer server;
    server.name = OPDS_PRESETS[i].name;
    server.url = OPDS_PRESETS[i].url;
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
