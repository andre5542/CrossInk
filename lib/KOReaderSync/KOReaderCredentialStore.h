#pragma once
#include <ArduinoJson.h>
#include <HttpHeader.h>
#include <PersistableStore.h>

#include <array>
#include <cstdint>
#include <string>

// Document matching method for KOReader sync
enum class DocumentMatchMethod : uint8_t {
  FILENAME = 0,  // Match by filename (simpler, works across different file sources)
  BINARY = 1,    // Match by partial MD5 of file content (more accurate, but files must be identical)
};

// Legacy single setting, kept for older settings files and callers:
// ASK_EVERY_TIME is Prompt both ways, SMART is newer Silently, older Never.
enum class KOReaderSyncBehavior : uint8_t {
  ASK_EVERY_TIME = 0,
  SMART = 1,
};

// What to do when the server position is further on (newer) or further back
// (older) than this reader's, as in KOReader's progress sync.
enum class KOReaderSyncStrategy : uint8_t {
  SILENT = 0,  // move to the server position without asking
  PROMPT = 1,  // show both positions and ask
  NEVER = 2,   // keep this reader's position
};
constexpr uint8_t KOREADER_SYNC_STRATEGY_COUNT = 3;

// The outcome of comparing the two positions.
enum class KOReaderSyncDecision : uint8_t {
  USE_SERVER,           // move to the server position
  KEEP_LOCAL_AND_SYNC,  // keep this position and upload it
  KEEP_LOCAL,           // keep this position, leave the server's alone
  ASK,                  // show the choice
};

// Whether the configured server accepts the CrossPoint stats and clippings API.
enum class SyncServerSupport : uint8_t {
  UNKNOWN = 0,      // Not probed yet for the current server URL.
  SUPPORTED = 1,    // CrossPoint Sync (or compatible) extensions are available.
  UNSUPPORTED = 2,  // KOSync-only server: progress sync only.
};

/**
 * Singleton class for storing KOReader sync credentials on the SD card.
 * Passwords are XOR-obfuscated with the device's unique hardware MAC address
 * and base64-encoded before writing to JSON (not cryptographically secure,
 * but prevents casual reading and ties credentials to the specific device).
 */

// STORYTELLER speaks Storyteller's own API (bearer token, /api/v3 progress) instead
// of KOSync; KOReaderSyncClient routes its calls to StorytellerSync.
enum class KOReaderServerType : uint8_t { CROSSPOINT = 0, KOSYNC = 1, OTHER = 2, STORYTELLER = 3 };
constexpr uint8_t KOREADER_SERVER_TYPE_COUNT = 4;

class KOReaderCredentialStore : public PersistableStore<KOReaderCredentialStore> {
 private:
  KOReaderServerType serverType = KOReaderServerType::CROSSPOINT;
  std::array<HttpHeader, 2> customHeaders;
  std::string username;
  std::string password;
  std::string serverUrl;  // Custom sync server URL (empty = default)
  // Storyteller session token from "Link with code"; replaces the password.
  std::string storytellerToken;
  DocumentMatchMethod matchMethod = DocumentMatchMethod::FILENAME;  // Default to filename for compatibility
  // Off by default: syncing stats and clippings is always an explicit opt-in.
  bool syncStats = false;
  bool syncClippings = false;
  SyncServerSupport serverSupport = SyncServerSupport::UNKNOWN;
  std::string serverSupportUrl;  // Base URL serverSupport was learned for.
  bool sendMetadata = true;      // Send document metadata with progress sync
  // KOReader's defaults: ask before moving forward, never move back.
  KOReaderSyncStrategy syncNewer = KOReaderSyncStrategy::PROMPT;
  KOReaderSyncStrategy syncOlder = KOReaderSyncStrategy::NEVER;
  // Check the server when a book is opened and send the position when it is
  // closed. Off by default: each check restarts into the network mode.
  bool autoSync = false;

  // Private constructor for singleton
  KOReaderCredentialStore() = default;
  ~KOReaderCredentialStore() = default;

  friend class PersistableStore<KOReaderCredentialStore>;

 public:
  static const char* getFilePath() { return "/.crosspoint/koreader.json"; }
  void toJson(JsonDocument& doc) const;
  bool fromJson(JsonVariantConst doc);

  // Credential management
  void setCredentials(const std::string& user, const std::string& pass);
  const std::string& getUsername() const {
    ensureLoaded();
    return username;
  }
  const std::string& getPassword() const {
    ensureLoaded();
    return password;
  }

  // Get MD5 hash of password for API authentication
  std::string getMd5Password() const;

  // Username and password, or (Storyteller only) a linked token.
  bool hasCredentials() const;

  // Storyteller session token from the device link. Cleared when the server
  // URL or type changes, since it only works on the server that issued it,
  // and when a different username or password is set.
  void setStorytellerToken(const std::string& token);
  const std::string& getStorytellerToken() const {
    ensureLoaded();
    return storytellerToken;
  }
  bool hasStorytellerToken() const { return isStoryteller() && !getStorytellerToken().empty(); }
  // Signed in only by a linked token: when Storyteller rejects it (a link
  // lasts 30 days), the reader must be linked again; there is nothing to retry.
  bool reliesOnLinkedToken() const { return hasStorytellerToken() && getPassword().empty(); }

  // Server URL management
  void setServerUrl(const std::string& url);
  const std::string& getServerUrl() const {
    ensureLoaded();
    return serverUrl;
  }

  // Get base URL for API calls (with http:// normalization if no protocol, falls back to default)
  std::string getBaseUrl() const;

  // Whether API calls target the CrossPoint sync server that supports protocol extensions.
  bool usesCrossPointSyncServer() const;

  void setServerType(KOReaderServerType type);
  KOReaderServerType getServerType() const {
    ensureLoaded();
    return serverType;
  }
  bool supportsRichProgress() const {
    const auto type = getServerType();
    return type == KOReaderServerType::CROSSPOINT || type == KOReaderServerType::OTHER;
  }
  bool isStoryteller() const { return getServerType() == KOReaderServerType::STORYTELLER; }
  bool supportsExtendedMetadata() const { return getServerType() == KOReaderServerType::OTHER; }
  bool setCustomHeader(size_t index, const std::string& name, const std::string& value);
  const std::array<HttpHeader, 2>& getCustomHeaders() const {
    ensureLoaded();
    return customHeaders;
  }

  // Document matching method
  void setMatchMethod(DocumentMatchMethod method);
  DocumentMatchMethod getMatchMethod() const {
    ensureLoaded();
    return matchMethod;
  }

  // Send metadata setting
  void setSendMetadata(bool enabled);
  bool getSendMetadata() const {
    ensureLoaded();
    return sendMetadata;
  }

  // Effective "include in sync" values: the user's choice, except that an
  // unsupported server always reads as off.
  void setSyncStats(bool enabled);
  bool getSyncStats() const;
  void setSyncClippings(bool enabled);
  bool getSyncClippings() const;

  // Server capability for the current base URL. The default server is always
  // CrossPoint Sync; other servers stay UNKNOWN until probed or an upload answers.
  SyncServerSupport getServerSupport() const;
  // Persists only when the value changes for the current server.
  void setServerSupport(SyncServerSupport support);

  // Sync behavior. The legacy pair maps onto the two strategies below.
  void setSyncBehavior(KOReaderSyncBehavior behavior);
  KOReaderSyncBehavior getSyncBehavior() const;
  void setSyncNewer(KOReaderSyncStrategy strategy);
  KOReaderSyncStrategy getSyncNewer() const {
    ensureLoaded();
    return syncNewer;
  }
  void setSyncOlder(KOReaderSyncStrategy strategy);
  KOReaderSyncStrategy getSyncOlder() const {
    ensureLoaded();
    return syncOlder;
  }
  // Positions within 0.1 percentage points count as the same and never reach
  // this; `local` and `remote` are 0..1.
  KOReaderSyncDecision decide(float local, float remote) const;
  void setAutoSync(bool enabled);
  bool getAutoSync() const {
    ensureLoaded();
    return autoSync;
  }
};

// Helper macro to access credential store
#define KOREADER_STORE KOReaderCredentialStore::getInstance()
