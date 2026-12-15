#include "storyteller/StorytellerClippings.h"

#include <ArduinoJson.h>
#include <HalStorage.h>
#include <JsonFileReader.h>
#include <KOReaderCredentialStore.h>
#include <Logging.h>
#include <Memory.h>
#include <StorytellerSync.h>
#include <SyncLog.h>
#include <Utf8.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "ClippingStore.h"
#include "clippings/ClippingIdentity.h"
#include "storyteller/StorytellerClippingIds.h"
#include "sync/SyncFiles.h"

namespace StorytellerClippings {
namespace {
constexpr const char* TAG = "StorytellerClip";
constexpr const char* DIRECTORY = "/.crosspoint/clipping-sync";
constexpr const char* RESPONSE_PATH = "/.crosspoint/clipping-sync/storyteller.tmp";
// A whole batch of sent annotations comes back with the server's copy of
// each (locations for every copy of the book), so allow far more than was sent.
constexpr size_t MAX_PUT_RESPONSE = 64 * 1024;
// Up to CHANGES_PER_PAGE annotations, each with a quote of up to
// CLIPPING_TEXT_MAX bytes (escaped) and its locations.
constexpr size_t CHANGES_PER_PAGE = 4;
constexpr size_t MAX_CHANGES_RESPONSE = CHANGES_PER_PAGE * (CLIPPING_TEXT_MAX * 6 + 8 * 1024);
// The request body is held in RAM during TLS: keep batches small. A single
// clipping may go over this on its own (its text is at most CLIPPING_TEXT_MAX).
constexpr size_t BATCH_BYTES = 3 * 1024;
constexpr size_t BATCH_ITEMS = 16;
// Before 2023 means the clock was never set.
constexpr time_t MIN_VALID_TIME = 1672531200;
constexpr const char* UNKNOWN_TIME = "2000-01-01T00:00:00.000Z";
constexpr size_t SCOPE_BYTES = 16;

enum class Support : uint8_t { Unknown, Yes, No };
// Asked once per boot; a sync always runs in a fresh network boot.
Support support = Support::Unknown;

struct Book {
  char uuid[37] = {};
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN] = {};
};

Result resultFor(const StorytellerSync::Error error) {
  switch (error) {
    case KOReaderSyncClient::OK:
      return Result::Ok;
    case KOReaderSyncClient::NETWORK_ERROR:
      return Result::Network;
    case KOReaderSyncClient::NO_CREDENTIALS:
    case KOReaderSyncClient::AUTH_FAILED:
    case KOReaderSyncClient::INVALID_AUTH_RESPONSE:
      return Result::Auth;
    case KOReaderSyncClient::LOW_MEMORY:
      return Result::LowMemory;
    case KOReaderSyncClient::BOOK_NOT_FOUND:
      // Not in the Storyteller library: nothing to sync for this book.
      return Result::Skipped;
    case KOReaderSyncClient::JSON_ERROR:
    case KOReaderSyncClient::RESPONSE_TOO_LARGE:
    case KOReaderSyncClient::STORAGE_ERROR:
      return Result::InvalidResponse;
    default:
      return Result::Server;
  }
}

Result resultForStatus(const int status) {
  StatsUploadClient::lastHttpCode = status;
  if (status >= 200 && status < 300) return Result::Ok;
  if (status <= 0) return Result::Network;
  if (status == 401 || status == 403) return Result::Auth;
  // An upstream Storyteller server, or one from before annotation sync.
  if (status == 404 || status == 405) return Result::Unsupported;
  LOG_ERR(TAG, "Storyteller answered HTTP %d", status);
  return Result::Server;
}

// One signed-in request whose answer is kept at RESPONSE_PATH.
Result call(const char* method, const std::string& pathAndQuery, const std::string& body, const size_t maxBytes) {
  StorytellerSync::Error error = KOReaderSyncClient::OK;
  const int status = StorytellerSync::request(method, pathAndQuery, body, RESPONSE_PATH, maxBytes, error);
  StatsUploadClient::lastHttpCode = status;
  if (error != KOReaderSyncClient::OK) return resultFor(error);
  return resultForStatus(status);
}

Result readResponse(JsonDocument& json, const JsonDocument& filter) {
  FsFile file;
  if (!Storage.openFileForRead(TAG, RESPONSE_PATH, file)) {
    LOG_ERR(TAG, "Cannot open the server's answer");
    return Result::InvalidResponse;
  }
  serialization::JsonFileReader reader(file);
  const auto error = deserializeJson(json, reader, DeserializationOption::Filter(filter));
  // Release the SD reader before the clippings file is opened.
  const bool closed = file.close();
  Storage.remove(RESPONSE_PATH);
  if (error || reader.failed() || !closed) {
    LOG_ERR(TAG, "Cannot read the server's answer: %s", error.c_str());
    return error == DeserializationError::NoMemory ? Result::LowMemory : Result::InvalidResponse;
  }
  return Result::Ok;
}

Result checkSupport() {
  if (support == Support::Yes) return Result::Ok;
  if (support == Support::No) return Result::Unsupported;
  const auto result = call("GET", "/api/v2/server/capabilities", std::string{}, 4096);
  if (result == Result::Unsupported) {
    support = Support::No;
    return result;
  }
  if (result != Result::Ok) return result;
  JsonDocument filter;
  filter["annotations"]["version"] = true;
  JsonDocument json;
  const auto read = readResponse(json, filter);
  if (read != Result::Ok) return read;
  const unsigned version = json["annotations"]["version"] | 0U;
  support = version >= 1 ? Support::Yes : Support::No;
  if (support == Support::No) LOG_INF(TAG, "This Storyteller server has no annotation sync");
  return support == Support::Yes ? Result::Ok : Result::Unsupported;
}

bool ensureDirectory() {
  return Storage.ensureDirectoryExists("/.crosspoint") && Storage.ensureDirectoryExists(DIRECTORY);
}

// Same scope rule as the CrossPoint clippings sync: one server, account and
// document. Clippings already bound to another server keep syncing there.
bool clippingScope(const std::string& document, char (&scope)[17]) {
  const std::string server = KOREADER_STORE.getBaseUrl();
  const std::string user = KOREADER_STORE.getUsername();
  return clippingSyncIdentity(0, std::to_string(server.size()) + ":" + server + user + ":" + document, scope);
}

// The cursor file is shared with the CrossPoint sync; its scope keeps the
// two apart, and a scope that does not match starts over from zero.
uint64_t readCursor(const std::string& path, const char* scope) {
  SyncFiles::Reader reader(path.c_str());
  uint8_t version = 0;
  char savedScope[17]{};
  uint64_t cursor = 0;
  if (reader.open() == SyncFiles::Reader::Source::None || !reader.pod(version) || version != 2 ||
      !reader.read(savedScope, 16) || strcmp(savedScope, scope) != 0 || !reader.pod(cursor) || !reader.atEnd())
    return 0;
  return cursor;
}

bool writeCursor(const std::string& path, const char* scope, const uint64_t cursor) {
  if (!ensureDirectory()) return false;
  SyncFiles::Writer writer(path.c_str());
  return writer.open() && writer.pod(uint8_t{2}) && writer.write(scope, 16) && writer.pod(cursor) && writer.commit();
}

Result findBook(const std::string& path, const std::string& document, Book& book) {
  std::string title;
  // A book with no clippings file yet is found by the download map alone.
  ClippingStore::readBookTitle(path, title);
  const size_t slash = path.find_last_of('/');
  const std::string fileName = slash == std::string::npos ? path : path.substr(slash + 1);
  const auto error = StorytellerSync::findBook(document, fileName, title, book.uuid, book.format);
  if (error == KOReaderSyncClient::BOOK_NOT_FOUND) LOG_INF(TAG, "%s is not in the Storyteller library", path.c_str());
  return resultFor(error);
}

void timestampText(const time_t seconds, char (&out)[32]) {
  if (seconds < 946684800)
    snprintf(out, sizeof(out), "%s", UNKNOWN_TIME);
  else
    StorytellerSync::formatTimestamp(seconds, out, sizeof(out));
}

void addDevice(JsonObject item) {
  char device[64];
  StorytellerSync::deviceUrl(device, sizeof(device));
  item["device"]["id"] = static_cast<const char*>(device);
  item["device"]["name"] = "CrossInk";
}

// Sends one batch. Every annotation must come back accepted; a rejected one
// is logged and reported, the rest of the batch still counts.
Result sendBatch(JsonDocument& batch, size_t& rejected) {
  std::string body;
  serializeJson(batch, body);
  batch.clear();
  auto result = call("PUT", "/api/v3/annotations", body, MAX_PUT_RESPONSE);
  std::string().swap(body);
  if (result != Result::Ok) {
    Storage.remove(RESPONSE_PATH);
    return result;
  }
  JsonDocument filter;
  filter["results"][0]["uuid"] = true;
  filter["results"][0]["status"] = true;
  filter["results"][0]["error"] = true;
  JsonDocument json;
  result = readResponse(json, filter);
  if (result != Result::Ok) return result;
  if (!json["results"].is<JsonArrayConst>()) return Result::InvalidResponse;
  for (JsonObjectConst item : json["results"].as<JsonArrayConst>()) {
    const char* status = item["status"] | "";
    if (strcmp(status, "rejected") == 0) {
      ++rejected;
      LOG_ERR(TAG, "Storyteller rejected %s: %s", item["uuid"] | "?", item["error"] | "");
    }
  }
  return Result::Ok;
}

// Queues one annotation, sending what is queued first when it would make the
// body too large.
Result queue(JsonDocument& batch, const JsonDocument& item, size_t& rejected, bool& sent) {
  if (item.overflowed()) return Result::LowMemory;
  const size_t itemBytes = measureJson(item);
  const size_t queued = batch["annotations"].size();
  if (queued && (queued >= BATCH_ITEMS || measureJson(batch) + itemBytes + 1 > BATCH_BYTES)) {
    const auto result = sendBatch(batch, rejected);
    if (result != Result::Ok) return result;
    sent = true;
  }
  if (!batch["annotations"].add(item) || batch.overflowed()) return Result::LowMemory;
  return Result::Ok;
}

Result flush(JsonDocument& batch, size_t& rejected, bool& sent) {
  if (batch["annotations"].size() == 0) return Result::Ok;
  const auto result = sendBatch(batch, rejected);
  if (result == Result::Ok) sent = true;
  return result;
}
}  // namespace

Result upload(const std::string& path, const std::string& document, const Cancel cancel, void* context) {
  StatsUploadClient::lastHttpCode = 0;
  if (!ensureDirectory()) {
    LOG_ERR(TAG, "Cannot create the clippings sync folder");
    return Result::InvalidResponse;
  }
  auto result = checkSupport();
  if (result != Result::Ok) return result;
  char scope[17];
  if (!clippingScope(document, scope) || !ClippingStore::prepareUploads(path, scope)) return Result::InvalidResponse;
  Book book;
  result = findBook(path, document, book);
  if (result != Result::Ok) return result;

  size_t rejected = 0;
  bool sent = false;
  JsonDocument batch;

  // Deletions first; sending one twice is harmless.
  char now[32];
  const time_t clock = time(nullptr);
  timestampText(clock >= MIN_VALID_TIME ? clock : 0, now);
  bool deletions = false;
  for (size_t i = 0; i <= CLIPPING_MAX_PER_BOOK; ++i) {
    if (cancel && cancel(context)) return Result::Cancelled;
    std::string key;
    bool done = false;
    if (!ClippingStore::readDeletionForUpload(path, i, key, done)) return Result::InvalidResponse;
    if (done) break;
    char uuid[37];
    if (!key.starts_with(scope) || !uuidFromSyncId(std::string_view(key).substr(SCOPE_BYTES), uuid)) continue;
    JsonDocument item;
    item["uuid"] = static_cast<const char*>(uuid);
    item["book"] = static_cast<const char*>(book.uuid);
    item["kind"] = "highlight";
    item["format"] = static_cast<const char*>(book.format);
    item["created"] = static_cast<const char*>(now);
    item["modified"] = static_cast<const char*>(now);
    item["deleted"] = static_cast<const char*>(now);
    addDevice(item.as<JsonObject>());
    result = queue(batch, item, rejected, sent);
    if (result != Result::Ok) return result;
    deletions = true;
  }
  if (deletions) {
    result = flush(batch, rejected, sent);
    if (result != Result::Ok) return result;
    // A rejected deletion stays queued for the next sync.
    if (!rejected && !ClippingStore::acknowledgeDeletions(path, scope)) return Result::InvalidResponse;
  }

  std::string text;
  for (size_t i = 0; i <= CLIPPING_MAX_PER_BOOK; ++i) {
    if (cancel && cancel(context)) return Result::Cancelled;
    Clipping clipping;
    std::string key;
    bool done = false;
    if (!ClippingStore::readForUpload(path, i, clipping, text, done, &key)) return Result::InvalidResponse;
    if (done) break;
    // Clippings from other devices are only ever deleted here.
    if (!clipping.uploaded || !clipping.scoped || !key.starts_with(scope)) continue;
    char uuid[37];
    if (!uuidFromSyncId(std::string_view(key).substr(SCOPE_BYTES), uuid)) {
      LOG_ERR(TAG, "Clipping %u has an id Storyteller cannot take", static_cast<unsigned>(i));
      ++rejected;
      continue;
    }
    if (text.empty() || text.size() > CLIPPING_TEXT_MAX) return Result::InvalidResponse;
    char created[32];
    timestampText(static_cast<time_t>(clippingUnixTimestamp(clipping.timestamp)), created);
    // The chapter is all the X3 knows of the position; the server finds the
    // text in it and works out exact positions for the other devices.
    char reference[64];
    snprintf(reference, sizeof(reference), "#crengine(/body[1]/DocFragment[%u]/body[1])",
             static_cast<unsigned>(clipping.spineIndex) + 1);
    JsonDocument item;
    item["uuid"] = static_cast<const char*>(uuid);
    item["book"] = static_cast<const char*>(book.uuid);
    item["kind"] = "highlight";
    item["format"] = static_cast<const char*>(book.format);
    item["created"] = static_cast<const char*>(created);
    item["modified"] = static_cast<const char*>(created);
    addDevice(item.as<JsonObject>());
    if (clipping.chapterTitle[0]) item["chapter"] = static_cast<const char*>(clipping.chapterTitle);
    item["quote"] = text.c_str();
    item["references"]["start"].add(static_cast<const char*>(reference));
    result = queue(batch, item, rejected, sent);
    if (result != Result::Ok) return result;
  }
  std::string().swap(text);
  result = flush(batch, rejected, sent);
  if (result != Result::Ok) return result;
  if (rejected) return Result::Server;
  return sent ? Result::Ok : Result::Skipped;
}

Result download(const std::string& path, const std::string& document, const Cancel cancel, void* context) {
  StatsUploadClient::lastHttpCode = 0;
  if (!ensureDirectory()) {
    LOG_ERR(TAG, "Cannot create the clippings sync folder");
    return Result::InvalidResponse;
  }
  auto result = checkSupport();
  if (result != Result::Ok) return result;
  char scope[17];
  if (!clippingScope(document, scope)) return Result::InvalidResponse;
  Book book;
  result = findBook(path, document, book);
  if (result != Result::Ok) return result;

  const std::string statePath = ClippingStore::syncStatePath(path);
  const uint64_t startingCursor =
      ClippingStore::hasStoredStateForFilePath(path, "epub") ? readCursor(statePath, scope) : 0;
  uint64_t cursor = startingCursor;
  bool received = false;
  bool deferredFull = false;
  bool retryingFull = false;
  for (size_t page = 0;; ++page) {
    if (cancel && cancel(context)) return Result::Cancelled;
    // Every change of the book is listed once; this bounds a broken server.
    if (page > 4096) return Result::InvalidResponse;
    char query[160];
    snprintf(query, sizeof(query), "/api/v3/annotations/changes?book=%s&since=%llu&limit=%u", book.uuid,
             static_cast<unsigned long long>(cursor), static_cast<unsigned>(CHANGES_PER_PAGE));
    result = call("GET", query, std::string{}, MAX_CHANGES_RESPONSE);
    if (result != Result::Ok) {
      Storage.remove(RESPONSE_PATH);
      return result;
    }
    JsonDocument filter;
    filter["cursor"] = true;
    filter["more"] = true;
    auto annotation = filter["annotations"][0];
    annotation["uuid"] = true;
    annotation["kind"] = true;
    annotation["deleted"] = true;
    annotation["created"] = true;
    annotation["chapter"] = true;
    annotation["quote"] = true;
    annotation["locations"][static_cast<const char*>(book.format)]["start"] = true;
    JsonDocument json;
    result = readResponse(json, filter);
    if (result != Result::Ok) return result;
    const char* nextText = json["cursor"] | "";
    char* end = nullptr;
    const unsigned long long next = strtoull(nextText, &end, 10);
    if (!*nextText || !end || *end || !json["more"].is<bool>() || !json["annotations"].is<JsonArray>())
      return Result::InvalidResponse;
    const bool more = json["more"].as<bool>();
    for (JsonObject item : json["annotations"].as<JsonArray>()) {
      std::string id;
      if (!syncIdFromUuid(item["uuid"] | "", id)) return Result::InvalidResponse;
      const std::string key = std::string(scope) + id;
      const bool deleted = !item["deleted"].isNull();
      const char* kind = item["kind"] | "";
      const char* quote = item["quote"] | "";
      Clipping clip;
      std::string text;
      if (!deleted) {
        // The X3 keeps highlighted text only: no bookmarks, no bare notes.
        if (strcmp(kind, "bookmark") == 0 || !*quote) continue;
        int spine = -1;
        for (JsonVariantConst reference :
             item["locations"][static_cast<const char*>(book.format)]["start"].as<JsonArrayConst>()) {
          spine = spineIndexFromReference(reference | "");
          if (spine >= 0) break;
        }
        // Not placed in this copy yet (it comes back once it is), or the text
        // is not in it at all.
        if (spine < 0) continue;
        text = quote;
        if (text.size() > CLIPPING_TEXT_MAX) {
          const int keep = utf8SafeTruncateBuffer(text.data(), static_cast<int>(CLIPPING_TEXT_MAX));
          text.resize(keep > 0 ? static_cast<size_t>(keep) : 0);
        }
        if (text.empty()) continue;
        clip.spineIndex = static_cast<uint16_t>(spine);
        clip.startPage = 0;
        clip.endPage = 0;
        clip.pageCount = 1;
        const int64_t created = StorytellerSync::parseIsoTimestamp(item["created"] | "");
        clip.timestamp = created > 0 && created <= UINT32_MAX ? static_cast<uint32_t>(created) : 0;
        snprintf(clip.chapterTitle, sizeof(clip.chapterTitle), "%s", item["chapter"] | "");
        clip.chapterTitle[utf8SafeTruncateBuffer(clip.chapterTitle, strlen(clip.chapterTitle))] = '\0';
      }
      bool full = false;
      if (!ClippingStore::mergeFromSync(path, clip, text, key, deleted, &full)) {
        if (!full) return Result::InvalidResponse;
        deferredFull = true;
      }
      received = true;
    }
    json.clear();
    if (next < cursor) return Result::InvalidResponse;
    cursor = next;
    if (!deferredFull && cursor != startingCursor && !writeCursor(statePath, scope, cursor))
      return Result::InvalidResponse;
    if (!more) {
      if (deferredFull && !retryingFull) {
        // A later deletion may have made room for an earlier highlight.
        cursor = startingCursor;
        deferredFull = false;
        retryingFull = true;
        continue;
      }
      if (deferredFull) {
        LOG_ERR(TAG, "Book clipping limit reached");
        return Result::InvalidResponse;
      }
      return received ? Result::Ok : Result::Skipped;
    }
  }
}

void forgetServer() { support = Support::Unknown; }

Result sync(const std::string& path, const std::string& document, const Cancel cancel, void* context) {
  StatsUploadClient::lastHttpCode = 0;
  const auto perform = [&]() {
    const auto sent = upload(path, document, cancel, context);
    if (!StatsUploadClient::settled(sent)) return sent;
    const auto received = download(path, document, cancel, context);
    if (received == Result::Skipped) return sent;
    return received;
  };
  const auto result = perform();
  LOG_INF(TAG, "Clippings sync finished: result %d, HTTP %d", static_cast<int>(result),
          StatsUploadClient::lastHttpCode);
  SyncLog::record("SYNC", "/api/v3/annotations", StatsUploadClient::lastHttpCode,
                  StatsUploadClient::failed(result) ? "clippings-incomplete" : "complete-or-unsupported");
  return result;
}
}  // namespace StorytellerClippings
