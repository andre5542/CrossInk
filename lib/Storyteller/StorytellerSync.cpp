#include "StorytellerSync.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HalStorage.h>
#include <HttpHeader.h>
#include <JsonFileReader.h>
#include <Logging.h>
#include <SecureHttpClient.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "KOReaderCredentialStore.h"
#include "Memory.h"

namespace StorytellerSync {
namespace {

constexpr const char* TAG = "Storyteller";
constexpr const char* MAP_PATH = "/.crosspoint/storyteller_books.tsv";
constexpr const char* RESPONSE_PATH = "/.crosspoint/storyteller.tmp";
// Library search results carry every book field (descriptions included), so
// they are staged on SD and parsed through a filter instead of held in RAM.
constexpr size_t MAX_SEARCH_BYTES = 128 * 1024;
constexpr size_t MAX_PROGRESS_BYTES = 16 * 1024;
constexpr size_t MAX_TOKEN_BYTES = 2048;
constexpr size_t UUID_LEN = 36;
// One map line: uuid, format, document hash, file name. FAT names are <= 255
// bytes, so 384 covers the longest line; allocated once per lookup.
constexpr size_t MAP_LINE_CAP = 384;
// Before 2023 means the clock was never set; Storyteller would reject the
// position as older than any it already has.
constexpr time_t MIN_VALID_TIME = 1672531200;

// Bearer token for this boot. The sync flow runs in a fresh network boot, so
// a token is requested at most once per sync; nothing is written to SD.
std::string accessToken;

struct BookRef {
  char uuid[UUID_LEN + 1] = {};
  char format[12] = "ebook";
};

bool isUuid(const char* text, size_t length) {
  if (length != UUID_LEN) return false;
  for (size_t i = 0; i < UUID_LEN; i++) {
    const char c = text[i];
    const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? c != '-' : !std::isxdigit(static_cast<unsigned char>(c))) return false;
  }
  return true;
}

const char* baseName(const std::string& path) {
  const auto slash = path.find_last_of('/');
  return slash == std::string::npos ? path.c_str() : path.c_str() + slash + 1;
}

// application/x-www-form-urlencoded and query values: keep unreserved bytes.
std::string percentEncode(const std::string& value) {
  static constexpr char HEX_DIGITS[] = "0123456789ABCDEF";  // Arduino defines HEX
  std::string out;
  out.reserve(value.size() * 3);
  for (const unsigned char c : value) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(HEX_DIGITS[c >> 4]);
      out.push_back(HEX_DIGITS[c & 0x0F]);
    }
  }
  return out;
}

std::string percentDecode(const char* value) {
  std::string out;
  out.reserve(std::strlen(value));
  for (const char* p = value; *p; p++) {
    if (*p == '%' && std::isxdigit(static_cast<unsigned char>(p[1])) &&
        std::isxdigit(static_cast<unsigned char>(p[2]))) {
      const char hex[3] = {p[1], p[2], '\0'};
      out.push_back(static_cast<char>(std::strtol(hex, nullptr, 16)));
      p += 2;
    } else {
      out.push_back(*p);
    }
  }
  return out;
}

bool sameTitle(const char* a, const char* b) {
  // Case-insensitive, ignoring surrounding and repeated whitespace.
  auto skipSpace = [](const char*& p) {
    while (*p && std::isspace(static_cast<unsigned char>(*p))) p++;
  };
  skipSpace(a);
  skipSpace(b);
  while (*a && *b) {
    if (std::isspace(static_cast<unsigned char>(*a)) && std::isspace(static_cast<unsigned char>(*b))) {
      skipSpace(a);
      skipSpace(b);
      continue;
    }
    if (std::tolower(static_cast<unsigned char>(*a)) != std::tolower(static_cast<unsigned char>(*b))) return false;
    a++;
    b++;
  }
  skipSpace(a);
  skipSpace(b);
  return *a == '\0' && *b == '\0';
}

bool insufficientHeap() {
  const uint32_t freeHeap = ESP.getFreeHeap();
  const uint32_t maxAlloc = ESP.getMaxAllocHeap();
  if (freeHeap < KOReaderSyncClient::MIN_FREE_HEAP_FOR_TLS ||
      maxAlloc < KOReaderSyncClient::MIN_MAX_ALLOC_HEAP_FOR_TLS) {
    LOG_ERR(TAG, "Not enough heap for a request: %u free, %u max alloc", static_cast<unsigned>(freeHeap),
            static_cast<unsigned>(maxAlloc));
    return true;
  }
  return false;
}

// Sends one request. A 2xx response body (up to maxBytes) is written to
// RESPONSE_PATH; other bodies are discarded. Returns the HTTP status, or a
// negative value when the request did not complete.
int send(const char* method, const std::string& url, const char* contentType, const std::string& body,
         const bool withToken, const size_t maxBytes, Error& error, const bool keepErrorBody = false,
         const char* responsePath = RESPONSE_PATH) {
  error = KOReaderSyncClient::OK;
  if (insufficientHeap()) {
    error = KOReaderSyncClient::LOW_MEMORY;
    return -1;
  }
  if (!Storage.ensureDirectoryExists("/.crosspoint")) {
    error = KOReaderSyncClient::STORAGE_ERROR;
    return -1;
  }
  FsFile file;
  if (!Storage.openFileForWrite(TAG, responsePath, file)) {
    error = KOReaderSyncClient::STORAGE_ERROR;
    return -1;
  }
  freeink::SecureHttpClient http;
  http.setInsecure();
  if (!http.begin(url)) {
    LOG_ERR(TAG, "Bad URL: %s", url.c_str());
    file.close();
    error = KOReaderSyncClient::NETWORK_ERROR;
    return -1;
  }
  http.addHeader("Accept", "application/json");
  if (withToken) http.addHeader("Authorization", "Bearer " + accessToken);
  if (contentType) http.addHeader("Content-Type", contentType);
  applyCustomHttpHeaders(http, KOREADER_STORE.getCustomHeaders());

  size_t stored = 0;
  bool tooLarge = false;
  bool writeFailed = false;
  // A GET carries no payload (and so no Content-Length header).
  const auto* payload = body.empty() ? nullptr : reinterpret_cast<const uint8_t*>(body.data());
  const int status = http.sendRequest(method, payload, body.size(), [&](const uint8_t* data, const size_t length) {
    const int code = http.getStatus();
    if ((code < 200 || code >= 300) && !keepErrorBody) return true;  // drain error bodies
    if (length > maxBytes - stored) {
      tooLarge = true;
      return false;
    }
    if (file.write(data, length) != length) {
      writeFailed = true;
      return false;
    }
    stored += length;
    return true;
  });
  const bool complete = http.responseComplete() || (status == 204 && stored == 0);
  http.end();
  const bool synced = file.sync();
  const bool closed = file.close() && synced;
  KOReaderSyncClient::lastHttpCode = status;
  KOReaderSyncClient::lastTransportError = status < 0 ? status : 0;
  // Nothing worth parsing was kept: do not leave the empty file behind.
  if (status <= 0 || ((status < 200 || status >= 300) && !keepErrorBody)) Storage.remove(responsePath);
  if (status <= 0) {
    error = KOReaderSyncClient::NETWORK_ERROR;
    return status;
  }
  if ((status >= 200 && status < 300) || keepErrorBody) {
    if (tooLarge) {
      LOG_ERR(TAG, "Response larger than %u bytes", static_cast<unsigned>(maxBytes));
      error = KOReaderSyncClient::RESPONSE_TOO_LARGE;
    } else if (writeFailed || !closed) {
      LOG_ERR(TAG, "Cannot store response");
      error = KOReaderSyncClient::STORAGE_ERROR;
    } else if (!complete) {
      LOG_ERR(TAG, "Incomplete response");
      error = KOReaderSyncClient::NETWORK_ERROR;
    }
  }
  return status;
}

Error parseResponse(JsonDocument& doc, const JsonDocument& filter) {
  FsFile file;
  if (!Storage.openFileForRead(TAG, RESPONSE_PATH, file)) return KOReaderSyncClient::STORAGE_ERROR;
  serialization::JsonFileReader reader(file);
  const auto result = deserializeJson(doc, reader, DeserializationOption::Filter(filter));
  file.close();
  Storage.remove(RESPONSE_PATH);
  if (reader.failed()) return KOReaderSyncClient::STORAGE_ERROR;
  if (result) {
    LOG_ERR(TAG, "JSON error: %s", result.c_str());
    return result == DeserializationError::NoMemory ? KOReaderSyncClient::LOW_MEMORY : KOReaderSyncClient::JSON_ERROR;
  }
  return KOReaderSyncClient::OK;
}

Error statusError(const int status) {
  // 404 is an answer (no such book or position), not a failure worth logging.
  if (status != 404) LOG_ERR(TAG, "Storyteller answered HTTP %d", status);
  if (status == 401 || status == 403) return KOReaderSyncClient::AUTH_FAILED;
  if (status == 404) return KOReaderSyncClient::NOT_FOUND;
  return KOReaderSyncClient::SERVER_ERROR;
}

bool hasPassword() { return !KOREADER_STORE.getUsername().empty() && !KOREADER_STORE.getPassword().empty(); }

Error signInWithPassword();

// A linked token is used as is; it is checked only by authenticate().
Error ensureToken() {
  if (!accessToken.empty()) return KOReaderSyncClient::OK;
  if (KOREADER_STORE.hasStorytellerToken()) {
    accessToken = KOREADER_STORE.getStorytellerToken();
    return KOReaderSyncClient::OK;
  }
  return signInWithPassword();
}

// Sends with the bearer token. A rejected token is replaced once by a
// password sign-in when a password is set.
int sendAuthorized(const char* method, const std::string& url, const char* contentType, const std::string& body,
                   const size_t maxBytes, Error& error, const char* responsePath = RESPONSE_PATH) {
  error = ensureToken();
  if (error != KOReaderSyncClient::OK) return -1;
  int status = send(method, url, contentType, body, true, maxBytes, error, false, responsePath);
  if (status == 401 && error == KOReaderSyncClient::OK && hasPassword()) {
    LOG_INF(TAG, "Token rejected; signing in again");
    error = signInWithPassword();
    if (error != KOReaderSyncClient::OK) return -1;
    status = send(method, url, contentType, body, true, maxBytes, error, false, responsePath);
  }
  if (status == 401 && error == KOReaderSyncClient::OK) LOG_ERR(TAG, "Storyteller rejected the sign-in; link again");
  return status;
}

// --- book map --------------------------------------------------------------

// Finds the newest line for this document hash or file name. Sets
// `needsDocument` when it matched by name only, so the hash gets recorded.
bool findMapped(const std::string& documentHash, const char* fileName, BookRef& out, bool& needsDocument) {
  FsFile file;
  if (!Storage.exists(MAP_PATH) || !Storage.openFileForRead(TAG, MAP_PATH, file)) return false;
  const auto line = makeUniqueNoThrow<char[]>(MAP_LINE_CAP);
  if (!line) {
    LOG_ERR(TAG, "Cannot allocate %u bytes for the book map", static_cast<unsigned>(MAP_LINE_CAP));
    file.close();
    return false;
  }
  bool found = false;
  size_t length = 0;
  bool overflow = false;
  char chunk[64];
  auto consider = [&]() {
    line[length] = '\0';
    // uuid \t format \t document \t file name
    char* fields[4] = {line.get(), nullptr, nullptr, nullptr};
    for (int i = 1; i < 4; i++) {
      char* tab = std::strchr(fields[i - 1], '\t');
      if (!tab) return;
      *tab = '\0';
      fields[i] = tab + 1;
    }
    if (!isUuid(fields[0], std::strlen(fields[0])) || std::strlen(fields[1]) >= sizeof(out.format)) return;
    const bool byDocument = !documentHash.empty() && documentHash == fields[2];
    const bool byName = fileName && *fileName && std::strcmp(fileName, fields[3]) == 0;
    if (!byDocument && !byName) return;
    std::memcpy(out.uuid, fields[0], UUID_LEN + 1);
    std::strcpy(out.format, fields[1]);
    needsDocument = !byDocument && !documentHash.empty();
    found = true;
  };
  int read;
  while ((read = file.read(chunk, sizeof(chunk))) > 0) {
    for (int i = 0; i < read; i++) {
      if (chunk[i] == '\n') {
        if (!overflow) consider();
        length = 0;
        overflow = false;
      } else if (length + 1 < MAP_LINE_CAP) {
        line[length++] = chunk[i];
      } else {
        overflow = true;
      }
    }
  }
  file.close();
  return found;
}

void appendMapped(const BookRef& ref, const std::string& documentHash, const char* fileName) {
  if (!Storage.ensureDirectoryExists("/.crosspoint")) return;
  HalFile file = Storage.open(MAP_PATH, O_WRONLY | O_CREAT | O_APPEND);
  if (!file) {
    LOG_ERR(TAG, "Cannot open the book map");
    return;
  }
  char head[UUID_LEN + 16];
  snprintf(head, sizeof(head), "%s\t%s\t", ref.uuid, ref.format);
  const char* name = fileName ? fileName : "";
  const bool ok = file.write(head, std::strlen(head)) == std::strlen(head) &&
                  file.write(documentHash.data(), documentHash.size()) == documentHash.size() &&
                  file.write("\t", 1) == 1 && file.write(name, std::strlen(name)) == std::strlen(name) &&
                  file.write("\n", 1) == 1;
  if (!ok || !file.close()) LOG_ERR(TAG, "Cannot update the book map");
}

// Looks the title up in the library; only an exact (case-insensitive) title
// match is accepted, so a different edition or a similar title never syncs.
Error searchByTitle(const std::string& title, BookRef& out) {
  if (title.empty()) return KOReaderSyncClient::BOOK_NOT_FOUND;
  const std::string url = KOREADER_STORE.getBaseUrl() + "/api/v2/books?limit=20&search=" + percentEncode(title);
  Error error;
  const int status = sendAuthorized("GET", url, nullptr, std::string{}, MAX_SEARCH_BYTES, error);
  if (error != KOReaderSyncClient::OK) return error;
  if (status == 401 || status == 403) return KOReaderSyncClient::AUTH_FAILED;
  if (status < 200 || status >= 300) return KOReaderSyncClient::SERVER_ERROR;
  JsonDocument filter;
  filter[0]["uuid"] = true;
  filter[0]["title"] = true;
  filter[0]["ebook"]["uuid"] = true;
  filter[0]["ebook"]["missing"] = true;
  JsonDocument doc;
  error = parseResponse(doc, filter);
  if (error != KOReaderSyncClient::OK) return error;
  for (JsonObjectConst book : doc.as<JsonArrayConst>()) {
    const char* uuid = book["uuid"] | "";
    const char* bookTitle = book["title"] | "";
    if (isUuid(uuid, std::strlen(uuid)) && sameTitle(bookTitle, title.c_str())) {
      std::memcpy(out.uuid, uuid, UUID_LEN + 1);
      // A book imported only as a read-aloud EPUB has no plain ebook copy, and
      // Storyteller keeps the record of an ebook whose file went missing but
      // cannot place a position in it.
      const bool hasEbook = !book["ebook"].isNull() && !book["ebook"]["missing"].as<bool>();  // SQLite sends 0/1
      std::strcpy(out.format, hasEbook ? "ebook" : "readaloud");
      LOG_INF(TAG, "Matched \"%s\" to Storyteller book %s", title.c_str(), out.uuid);
      return KOReaderSyncClient::OK;
    }
  }
  LOG_ERR(TAG, "No Storyteller book titled \"%s\"", title.c_str());
  return KOReaderSyncClient::BOOK_NOT_FOUND;
}

// `fromMap` reports whether the book came from the saved map, which can be
// stale: re-importing a book on the server gives it a new uuid.
Error resolveBook(const std::string& documentHash, const std::string& fileName, const std::string& title, BookRef& out,
                  bool& fromMap) {
  bool needsDocument = false;
  fromMap = findMapped(documentHash, fileName.c_str(), out, needsDocument);
  if (fromMap) {
    if (needsDocument) appendMapped(out, documentHash, fileName.c_str());
    return KOReaderSyncClient::OK;
  }
  const Error error = searchByTitle(title, out);
  if (error == KOReaderSyncClient::OK) appendMapped(out, documentHash, fileName.c_str());
  return error;
}

// Called when Storyteller answers 404 for a book taken from the map. Looks the
// title up again; when the library now holds it under another uuid (the book
// was removed and imported again), the map gets a newer line and `ref` points
// at the new copy. Returns false when the saved book is still the right one.
bool remapAfterNotFound(const std::string& documentHash, const std::string& fileName, const std::string& title,
                        BookRef& ref) {
  BookRef fresh;
  if (searchByTitle(title, fresh) != KOReaderSyncClient::OK) return false;
  if (std::strcmp(fresh.uuid, ref.uuid) == 0 && std::strcmp(fresh.format, ref.format) == 0) return false;
  LOG_INF(TAG, "Storyteller book %s is gone; now %s (%s)", ref.uuid, fresh.uuid, fresh.format);
  appendMapped(fresh, documentHash, fileName.c_str());
  ref = fresh;
  return true;
}

std::string progressUrl(const BookRef& ref) {
  return KOREADER_STORE.getBaseUrl() + "/api/v3/books/" + ref.uuid + "/progress?format=" + ref.format;
}

// Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant's algorithm).
int64_t daysFromCivil(int64_t y, const unsigned m, const unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

void formatIsoTimestamp(const time_t seconds, char* out, const size_t capacity) {
  struct tm utc{};
  gmtime_r(&seconds, &utc);
  strftime(out, capacity, "%Y-%m-%dT%H:%M:%S.000Z", &utc);
}

}  // namespace

int64_t parseIsoTimestamp(const char* value) {
  if (!value) return -1;
  int year, month, day, hour, minute, second;
  if (std::sscanf(value, "%4d-%2d-%2dT%2d:%2d:%2d", &year, &month, &day, &hour, &minute, &second) != 6) return -1;
  if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 60) return -1;
  // Offsets other than Z are not produced by Storyteller; the seconds are UTC.
  return daysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day)) * 86400 + hour * 3600 +
         minute * 60 + second;
}

namespace {

// A server started on 0.0.0.0, or reached as localhost, puts that address in
// the link URL, which a phone cannot open. Use the address this reader used.
std::string reachableUrl(const std::string& uri) {
  const auto scheme = uri.find("://");
  if (scheme == std::string::npos) return uri;
  const size_t hostStart = scheme + 3;
  const size_t pathStart = uri.find('/', hostStart);
  const size_t hostEnd = std::min(uri.find(':', hostStart), pathStart);
  const std::string host =
      uri.substr(hostStart, hostEnd == std::string::npos ? std::string::npos : hostEnd - hostStart);
  if (host != "0.0.0.0" && host != "localhost" && host != "127.0.0.1") return uri;
  std::string base = KOREADER_STORE.getBaseUrl();
  while (!base.empty() && base.back() == '/') base.pop_back();
  return base + (pathStart == std::string::npos ? std::string{} : uri.substr(pathStart));
}

Error signInWithPassword() {
  accessToken.clear();
  if (!hasPassword()) return KOReaderSyncClient::NO_CREDENTIALS;
  const std::string url = KOREADER_STORE.getBaseUrl() + "/api/v2/token";
  const std::string body = "usernameOrEmail=" + percentEncode(KOREADER_STORE.getUsername()) +
                           "&password=" + percentEncode(KOREADER_STORE.getPassword());
  LOG_DBG(TAG, "Signing in: %s", url.c_str());
  Error error;
  const int status = send("POST", url, "application/x-www-form-urlencoded", body, false, MAX_TOKEN_BYTES, error);
  if (error != KOReaderSyncClient::OK) return error;
  if (status < 200 || status >= 300) {
    LOG_ERR(TAG, "Sign-in failed: HTTP %d", status);
    return status == 401 || status == 400 ? KOReaderSyncClient::AUTH_FAILED : KOReaderSyncClient::SERVER_ERROR;
  }
  JsonDocument filter;
  filter["access_token"] = true;
  JsonDocument doc;
  error = parseResponse(doc, filter);
  if (error != KOReaderSyncClient::OK) return error;
  const char* token = doc["access_token"] | "";
  if (!*token) {
    LOG_ERR(TAG, "Sign-in response has no access_token");
    return KOReaderSyncClient::INVALID_AUTH_RESPONSE;
  }
  accessToken = token;
  LOG_INF(TAG, "Signed in");
  return KOReaderSyncClient::OK;
}

// Asks the server who the token belongs to. Fills `username` when given.
Error checkToken(std::string* username) {
  Error error;
  const int status =
      send("GET", KOREADER_STORE.getBaseUrl() + "/api/v2/user", nullptr, std::string{}, true, MAX_TOKEN_BYTES, error);
  if (error != KOReaderSyncClient::OK) return error;
  if (status < 200 || status >= 300) {
    Storage.remove(RESPONSE_PATH);
    return statusError(status);
  }
  if (!username) {
    Storage.remove(RESPONSE_PATH);
    return KOReaderSyncClient::OK;
  }
  JsonDocument filter;
  filter["username"] = true;
  JsonDocument doc;
  error = parseResponse(doc, filter);
  if (error != KOReaderSyncClient::OK) return error;
  *username = doc["username"] | "";
  return KOReaderSyncClient::OK;
}

}  // namespace

Error authenticate() {
  accessToken.clear();
  if (!KOREADER_STORE.hasCredentials()) return KOReaderSyncClient::NO_CREDENTIALS;
  if (KOREADER_STORE.hasStorytellerToken()) {
    accessToken = KOREADER_STORE.getStorytellerToken();
    const Error error = checkToken(nullptr);
    if (error == KOReaderSyncClient::OK) {
      LOG_INF(TAG, "Linked token accepted");
      return error;
    }
    accessToken.clear();
    if (error != KOReaderSyncClient::AUTH_FAILED || !hasPassword()) return error;
    LOG_INF(TAG, "Linked token rejected; trying the password");
  }
  return signInWithPassword();
}

Error startDeviceLink(DeviceLink& out) {
  out = DeviceLink{};
  Error error;
  const int status = send("POST", KOREADER_STORE.getBaseUrl() + "/api/v2/device/start", nullptr, std::string{}, false,
                          MAX_TOKEN_BYTES, error);
  if (error != KOReaderSyncClient::OK) return error;
  if (status == 404) {
    LOG_ERR(TAG, "This Storyteller has no device linking");
    return KOReaderSyncClient::NOT_FOUND;
  }
  if (status < 200 || status >= 300) return statusError(status);
  JsonDocument filter;
  filter["device_code"] = true;
  filter["user_code"] = true;
  filter["verification_uri"] = true;
  filter["verification_uri_complete"] = true;
  filter["expires_in"] = true;
  filter["interval"] = true;
  JsonDocument doc;
  error = parseResponse(doc, filter);
  if (error != KOReaderSyncClient::OK) return error;
  out.deviceCode = doc["device_code"] | "";
  out.userCode = doc["user_code"] | "";
  out.verificationUri = reachableUrl(doc["verification_uri"] | "");
  out.verificationUriComplete = reachableUrl(doc["verification_uri_complete"] | "");
  out.intervalSeconds = doc["interval"] | 5u;
  out.expiresInSeconds = doc["expires_in"] | 900u;
  if (out.intervalSeconds == 0 || out.intervalSeconds > 60) out.intervalSeconds = 5;
  if (out.deviceCode.empty() || out.userCode.empty() || out.verificationUri.empty()) {
    LOG_ERR(TAG, "Device link response is missing fields");
    return KOReaderSyncClient::INVALID_AUTH_RESPONSE;
  }
  LOG_INF(TAG, "Link code %s at %s", out.userCode.c_str(), out.verificationUri.c_str());
  return KOReaderSyncClient::OK;
}

LinkState pollDeviceLink(DeviceLink& link, Error& error) {
  std::string body;
  {
    JsonDocument request;
    request["device_code"] = link.deviceCode.c_str();
    serializeJson(request, body);
  }
  const int status = send("POST", KOREADER_STORE.getBaseUrl() + "/api/v2/device/token", "application/json", body, false,
                          MAX_TOKEN_BYTES, error, true);
  if (status == 429) {
    // Rate limited before the code was looked at: plainly still pending.
    LOG_INF(TAG, "Link poll: HTTP 429, retrying");
    Storage.remove(RESPONSE_PATH);
    error = KOReaderSyncClient::OK;
    return LinkState::PENDING;
  }
  if (status >= 500) {
    // A busy or restarting server (or its proxy's HTML error page). The code
    // usually stays valid, so keep polling; a proxy timeout can also hide an
    // approval the server already handed out, hence LOST.
    LOG_INF(TAG, "Link poll: HTTP %d, retrying", status);
    Storage.remove(RESPONSE_PATH);
    error = KOReaderSyncClient::OK;
    return LinkState::LOST;
  }
  if (error != KOReaderSyncClient::OK) {
    Storage.remove(RESPONSE_PATH);
    // The request may have reached the server before the connection dropped.
    return error == KOReaderSyncClient::NETWORK_ERROR ? LinkState::LOST : LinkState::FAILED;
  }
  JsonDocument filter;
  filter["access_token"] = true;
  filter["error"] = true;
  JsonDocument doc;
  error = parseResponse(doc, filter);
  if (error != KOReaderSyncClient::OK) {
    // A cut 2xx reply still used up the code on the server.
    if (status >= 200 && status < 300) {
      LOG_ERR(TAG, "Link approval reply was unreadable");
      return LinkState::LOST;
    }
    return LinkState::FAILED;
  }
  if (status >= 200 && status < 300) {
    const char* token = doc["access_token"] | "";
    if (!*token) {
      LOG_ERR(TAG, "Link approval reply has no token");
      error = KOReaderSyncClient::INVALID_AUTH_RESPONSE;
      return LinkState::LOST;
    }
    accessToken = token;
    // Show whose account this is; a missing name is not worth failing over.
    std::string username;
    if (checkToken(&username) != KOReaderSyncClient::OK) username.clear();
    // Credentials first: changing them clears any token.
    if (!username.empty()) KOREADER_STORE.setCredentials(username, std::string{});
    KOREADER_STORE.setStorytellerToken(token);
    if (!KOREADER_STORE.saveToFile()) {
      LOG_ERR(TAG, "Cannot save the linked token");
      error = KOReaderSyncClient::STORAGE_ERROR;
      return LinkState::FAILED;
    }
    LOG_INF(TAG, "Linked to Storyteller as %s", username.empty() ? "(unknown)" : username.c_str());
    return LinkState::LINKED;
  }
  const char* code = doc["error"] | "";
  if (std::strcmp(code, "authorization_pending") == 0) return LinkState::PENDING;
  if (std::strcmp(code, "slow_down") == 0) {
    if (link.intervalSeconds < 60) link.intervalSeconds += 5;
    return LinkState::PENDING;
  }
  if (std::strcmp(code, "access_denied") == 0) {
    LOG_ERR(TAG, "Device link was declined");
    return LinkState::DENIED;
  }
  if (std::strcmp(code, "expired_token") == 0 || std::strcmp(code, "invalid_grant") == 0) {
    LOG_ERR(TAG, "Device link code expired (%s)", code);
    return LinkState::EXPIRED;
  }
  LOG_ERR(TAG, "Device link failed: HTTP %d %s", status, code);
  error = statusError(status);
  return LinkState::FAILED;
}

Error bearerToken(const bool renew, std::string& out) {
  const Error error = renew ? signInWithPassword() : ensureToken();
  if (error == KOReaderSyncClient::OK) out = accessToken;
  return error;
}

Error getProgress(const std::string& documentHash, const KOReaderMetadata* hint, KOReaderProgress& out) {
  if (!KOREADER_STORE.hasCredentials()) return KOReaderSyncClient::NO_CREDENTIALS;
  const std::string fileName = hint ? hint->filename : std::string{};
  const std::string title = hint ? hint->title : std::string{};
  BookRef ref;
  bool fromMap = false;
  Error error = resolveBook(documentHash, fileName, title, ref, fromMap);
  if (error != KOReaderSyncClient::OK) return error;

  int status = sendAuthorized("GET", progressUrl(ref), nullptr, std::string{}, MAX_PROGRESS_BYTES, error);
  if (error != KOReaderSyncClient::OK) return error;
  // 404 also means "no position yet", so only a different uuid in the library
  // shows the saved one is stale.
  if (status == 404 && fromMap && remapAfterNotFound(documentHash, fileName, title, ref)) {
    status = sendAuthorized("GET", progressUrl(ref), nullptr, std::string{}, MAX_PROGRESS_BYTES, error);
    if (error != KOReaderSyncClient::OK) return error;
  }
  if (status < 200 || status >= 300) return statusError(status);

  JsonDocument filter;
  filter["modified"] = true;
  filter["progression"] = true;
  filter["device"]["name"] = true;
  filter["device"]["id"] = true;
  filter["references"] = true;
  JsonDocument doc;
  error = parseResponse(doc, filter);
  if (error != KOReaderSyncClient::OK) return error;

  const float progression = doc["progression"] | -1.0f;
  if (!std::isfinite(progression) || progression < 0.0f || progression > 1.0f) {
    LOG_ERR(TAG, "Progress response has no progression");
    return KOReaderSyncClient::JSON_ERROR;
  }
  out = KOReaderProgress{};
  out.document = documentHash;
  out.percentage = progression;
  out.device = doc["device"]["name"] | "Storyteller";
  out.deviceId = doc["device"]["id"] | "";
  out.timestamp = parseIsoTimestamp(doc["modified"] | "");
  // The KOReader XPointer reference lands on the exact paragraph; without one
  // (an older server) the overall progression is used.
  for (JsonVariantConst item : doc["references"].as<JsonArrayConst>()) {
    const char* reference = item.as<const char*>();
    const char* start = reference ? std::strstr(reference, "crengine(") : nullptr;
    if (!start) continue;
    std::string xpath = percentDecode(start + std::strlen("crengine("));
    if (!xpath.empty() && xpath.back() == ')') xpath.pop_back();
    out.progress = std::move(xpath);
    break;
  }
  LOG_DBG(TAG, "Remote position %.4f from %s: %s", out.percentage, out.device.c_str(), out.progress.c_str());
  return KOReaderSyncClient::OK;
}

Error updateProgress(const KOReaderProgress& progress) {
  if (!KOREADER_STORE.hasCredentials()) return KOReaderSyncClient::NO_CREDENTIALS;
  if (progress.progress.empty()) {
    LOG_ERR(TAG, "Refusing to upload a position without an XPointer");
    return KOReaderSyncClient::SERVER_ERROR;
  }
  const time_t now = time(nullptr);
  if (now < MIN_VALID_TIME) {
    LOG_ERR(TAG, "Clock is not set; Storyteller would treat the position as old");
    return KOReaderSyncClient::SERVER_ERROR;
  }
  const std::string fileName = progress.metadata ? progress.metadata->filename : std::string{};
  const std::string title = progress.metadata ? progress.metadata->title : std::string{};
  BookRef ref;
  bool fromMap = false;
  Error error = resolveBook(progress.document, fileName, title, ref, fromMap);
  if (error != KOReaderSyncClient::OK) return error;

  std::string body;
  {
    char modified[32];
    formatIsoTimestamp(now, modified, sizeof(modified));
    char deviceId[64];
    deviceUrl(deviceId, sizeof(deviceId));
    JsonDocument doc;
    doc["modified"] = static_cast<const char*>(modified);
    doc["device"]["id"] = static_cast<const char*>(deviceId);
    doc["device"]["name"] = progress.device.empty() ? "CrossInk" : progress.device.c_str();
    const float pct = progress.percentage < 0.0f ? 0.0f : progress.percentage > 1.0f ? 1.0f : progress.percentage;
    doc["progression"] = pct;
    doc["references"].add("#crengine(" + progress.progress + ")");
    serializeJson(doc, body);
  }
  int status = sendAuthorized("POST", progressUrl(ref), "application/json", body, MAX_PROGRESS_BYTES, error);
  Storage.remove(RESPONSE_PATH);
  if (error != KOReaderSyncClient::OK) return error;
  // Storyteller answers 404 when the book itself is gone.
  if (status == 404 && fromMap && remapAfterNotFound(progress.document, fileName, title, ref)) {
    status = sendAuthorized("POST", progressUrl(ref), "application/json", body, MAX_PROGRESS_BYTES, error);
    Storage.remove(RESPONSE_PATH);
    if (error != KOReaderSyncClient::OK) return error;
  }
  if (status >= 200 && status < 300) return KOReaderSyncClient::OK;
  if (status == 409) LOG_ERR(TAG, "Storyteller already has a newer position for this book");
  const Error result = statusError(status);
  return result == KOReaderSyncClient::NOT_FOUND ? KOReaderSyncClient::BOOK_NOT_FOUND : result;
}

bool parseDownloadLink(const std::string_view url, char* uuid, char* format) {
  static constexpr char PREFIX[] = "/api/v2/books/";
  const auto at = url.find(PREFIX);
  if (at == std::string::npos) return false;
  const size_t start = at + sizeof(PREFIX) - 1;
  if (url.size() < start + UUID_LEN || url.compare(start + UUID_LEN, 6, "/files") != 0 ||
      !isUuid(url.data() + start, UUID_LEN))
    return false;
  std::memcpy(uuid, url.data() + start, UUID_LEN);
  uuid[UUID_LEN] = '\0';
  std::strcpy(format, "ebook");
  const auto at2 = url.find("format=", start);
  if (at2 != std::string::npos) {
    const auto end = url.find_first_of("&#", at2);
    const size_t length = (end == std::string::npos ? url.size() : end) - at2 - 7;
    if (length == 0 || length >= DOWNLOAD_FORMAT_LEN) return false;
    std::memcpy(format, url.data() + at2 + 7, length);
    format[length] = '\0';
  }
  return true;
}

bool keepEbookOnly(std::string& url) {
  char uuid[UUID_LEN + 1];
  char format[DOWNLOAD_FORMAT_LEN];
  if (!parseDownloadLink(url, uuid, format)) return true;
  if (std::strcmp(format, "ebook") != 0) return false;
  if (url.find("format=") == std::string::npos) {
    const size_t hash = url.find('#');
    const std::string add = std::string(url.find('?') == std::string::npos ? "?" : "&") + "format=ebook";
    url.insert(hash == std::string::npos ? url.size() : hash, add);
  }
  return true;
}

void rememberDownload(const std::string& url, const std::string& path) {
  BookRef ref;
  if (!parseDownloadLink(url, ref.uuid, ref.format)) return;
  if (std::strcmp(ref.format, "audiobook") == 0) return;  // nothing to read on the reader
  appendMapped(ref, std::string{}, baseName(path));
  LOG_INF(TAG, "Remembered %s as Storyteller book %s (%s)", baseName(path), ref.uuid, ref.format);
}

namespace {
// Calls `visit` with each complete map line (no newline), in file order.
template <typename Visit>
bool forEachMapLine(Visit&& visit) {
  FsFile file;
  if (!Storage.exists(MAP_PATH)) return true;
  if (!Storage.openFileForRead(TAG, MAP_PATH, file)) return false;
  const auto line = makeUniqueNoThrow<char[]>(MAP_LINE_CAP);
  if (!line) {
    LOG_ERR(TAG, "Cannot allocate %u bytes for the book map", static_cast<unsigned>(MAP_LINE_CAP));
    file.close();
    return false;
  }
  size_t length = 0;
  bool overflow = false;
  char chunk[64];
  int read;
  while ((read = file.read(chunk, sizeof(chunk))) > 0) {
    for (int i = 0; i < read; ++i) {
      if (chunk[i] == '\n') {
        line[length] = '\0';
        if (!overflow) visit(line.get(), length);
        length = 0;
        overflow = false;
      } else if (length + 1 < MAP_LINE_CAP) {
        line[length++] = chunk[i];
      } else {
        overflow = true;
      }
    }
  }
  return file.close();
}

// "uuid\tformat" of a map line, or empty when the line is not one.
std::string mapLineBook(const char* line) {
  const char* tab = std::strchr(line, '\t');
  if (!tab || tab - line != static_cast<ptrdiff_t>(UUID_LEN) || !isUuid(line, UUID_LEN)) return {};
  const char* end = std::strchr(tab + 1, '\t');
  return end ? std::string(line, static_cast<size_t>(end - line)) : std::string{};
}
}  // namespace

size_t forgetDownloads(const std::vector<std::string>& fileNames) {
  if (fileNames.empty() || !Storage.exists(MAP_PATH)) return 0;
  // Pass 1: the books saved under these names.
  std::vector<std::string> books;
  const bool read = forEachMapLine([&](const char* line, size_t) {
    const char* name = std::strrchr(line, '\t');
    if (!name || !*++name) return;
    if (std::find(fileNames.begin(), fileNames.end(), name) == fileNames.end()) return;
    std::string book = mapLineBook(line);
    if (!book.empty() && std::find(books.begin(), books.end(), book) == books.end()) books.push_back(std::move(book));
  });
  if (!read || books.empty()) return 0;
  // Pass 2: copy every other line, then replace the map.
  static constexpr const char* TMP_PATH = "/.crosspoint/storyteller_books.tsv.tmp";
  Storage.remove(TMP_PATH);
  HalFile out = Storage.open(TMP_PATH, O_WRONLY | O_CREAT | O_TRUNC);
  if (!out) {
    LOG_ERR(TAG, "Cannot rewrite the book map");
    return 0;
  }
  bool ok = true;
  const bool copied = forEachMapLine([&](const char* line, const size_t length) {
    const std::string book = mapLineBook(line);
    if (!book.empty() && std::find(books.begin(), books.end(), book) != books.end()) return;
    ok = ok && out.write(line, length) == length && out.write("\n", 1) == 1;
  });
  ok = out.close() && copied && ok;
  if (!ok || !Storage.remove(MAP_PATH) || !Storage.rename(TMP_PATH, MAP_PATH)) {
    LOG_ERR(TAG, "Cannot replace the book map");
    return 0;
  }
  LOG_INF(TAG, "Forgot %u deleted Storyteller books", static_cast<unsigned>(books.size()));
  return books.size();
}

size_t forEachMappedBook(const size_t offset,
                         void (*visit)(const char* uuid, const char* format, const char* fileName, void* context),
                         void* context) {
  FsFile file;
  if (!Storage.exists(MAP_PATH) || !Storage.openFileForRead(TAG, MAP_PATH, file)) return offset;
  if (!file.seekSet(offset)) {
    file.close();
    return offset;
  }
  // uuid \t format \t document hash \t file name. The hash (32 hex digits)
  // and a FAT name (<= 255 bytes) fit; a longer line reports no name.
  const auto line = makeUniqueNoThrow<char[]>(MAP_LINE_CAP);
  if (!line) {
    LOG_ERR(TAG, "Cannot allocate %u bytes for the book map", static_cast<unsigned>(MAP_LINE_CAP));
    file.close();
    return offset;
  }
  char* head = line.get();
  bool overflow = false;
  size_t length = 0;
  size_t lineStart = offset;
  size_t position = offset;
  char chunk[64];
  int read;
  while ((read = file.read(chunk, sizeof(chunk))) > 0) {
    for (int i = 0; i < read; ++i, ++position) {
      if (chunk[i] != '\n') {
        if (length + 1 < MAP_LINE_CAP) {
          head[length++] = chunk[i];
        } else {
          overflow = true;
        }
        continue;
      }
      head[length] = '\0';
      char* tab = std::strchr(head, '\t');
      if (tab && tab - head == static_cast<ptrdiff_t>(UUID_LEN) && isUuid(head, UUID_LEN)) {
        *tab = '\0';
        char* end = std::strchr(tab + 1, '\t');
        const char* fileName = "";
        if (end) {
          *end = '\0';
          char* name = std::strchr(end + 1, '\t');
          if (name && !overflow) fileName = name + 1;  // a cut name would match nothing
        }
        visit(head, tab + 1, fileName, context);
      }
      length = 0;
      overflow = false;
      lineStart = position + 1;
    }
  }
  file.close();
  return lineStart;  // a half-written last line is read next time
}

void deviceUrl(char* out, const size_t capacity) {
  char readerId[32];
  if (!KOReaderSyncClient::readerId(readerId, sizeof(readerId))) snprintf(readerId, sizeof(readerId), "crossink");
  // Storyteller requires the device id to be a URL.
  snprintf(out, capacity, "http://%s.local/", readerId);
}

void formatTimestamp(const time_t seconds, char* out, const size_t capacity) {
  formatIsoTimestamp(seconds, out, capacity);
}

Error findBook(const std::string& documentHash, const std::string& fileName, const std::string& title, char* uuid,
               char* format) {
  if (!KOREADER_STORE.hasCredentials()) return KOReaderSyncClient::NO_CREDENTIALS;
  BookRef ref;
  bool fromMap = false;
  const Error error = resolveBook(documentHash, fileName, title, ref, fromMap);
  if (error != KOReaderSyncClient::OK) return error;
  std::memcpy(uuid, ref.uuid, UUID_LEN + 1);
  snprintf(format, DOWNLOAD_FORMAT_LEN, "%s", ref.format);
  return KOReaderSyncClient::OK;
}

int request(const char* method, const std::string& pathAndQuery, const std::string& body, const char* responsePath,
            const size_t maxBytes, Error& error) {
  if (!KOREADER_STORE.hasCredentials()) {
    error = KOReaderSyncClient::NO_CREDENTIALS;
    return -1;
  }
  return sendAuthorized(method, KOREADER_STORE.getBaseUrl() + pathAndQuery, body.empty() ? nullptr : "application/json",
                        body, maxBytes, error, responsePath);
}
}  // namespace StorytellerSync
