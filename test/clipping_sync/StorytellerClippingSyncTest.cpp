#include <ArduinoJson.h>
#include <HalStorage.h>
#include <KOReaderCredentialStore.h>
#include <StorytellerSync.h>
#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "ArrayHeap.h"
#include "BookmarkStore.h"
#include "ClippingStore.h"
#include "activities/reader/ReadingStatsUtils.h"
#include "storyteller/StorytellerClippings.h"

namespace {
constexpr const char* BOOK = "/books/test.epub";
constexpr const char* BOOK_UUID = "fab7ab79-16a1-598d-88ac-f282683c5add";
const std::string DOCUMENT(32, 'a');
using Result = StatsUploadClient::Result;

// An in-memory Storyteller server with the annotation API.
struct Server {
  bool annotations = true;  // false: an upstream Storyteller (404)
  bool knowsBook = true;
  bool offline = false;
  bool placeOwn = true;  // give sent highlights locations, as the server does once placed
  uint64_t revision = 0;
  // uuid -> annotation as the server returns it, with its revision
  std::map<std::string, std::string> rows;
  std::map<std::string, uint64_t> revisions;
  std::string lastPut;
  unsigned puts = 0;
  unsigned sentAnnotations = 0;
};
Server server;

void saveRow(const std::string& uuid, JsonDocument& row) {
  std::string text;
  serializeJson(row, text);
  server.rows[uuid] = text;
  server.revisions[uuid] = ++server.revision;
}

// An annotation made on another device, already placed by the server.
void addRemote(const char* uuid, const char* kind, const char* quote, const char* start, bool deleted = false) {
  JsonDocument row;
  row["uuid"] = uuid;
  row["book"] = BOOK_UUID;
  row["kind"] = kind;
  row["created"] = "2026-12-14T20:57:00.000Z";
  row["deleted"] = deleted ? "2026-12-15T10:00:00.000Z" : nullptr;
  row["chapter"] = "Loomings";
  if (quote) row["quote"] = quote;
  if (start) row["locations"]["ebook"]["start"].add(start);
  saveRow(uuid, row);
}

// A bookmark made on another device, placed in this copy at a chapter and
// a position in it.
void addRemoteBookmark(const char* uuid, const char* start, float progression) {
  JsonDocument row;
  row["uuid"] = uuid;
  row["book"] = BOOK_UUID;
  row["kind"] = "bookmark";
  row["created"] = "2026-12-14T20:57:00.000Z";
  row["deleted"] = nullptr;
  row["chapter"] = "The Carpet-Bag";
  if (start) {
    row["locations"]["ebook"]["start"].add(start);
    row["readium"]["ebook"]["progression"] = progression;
  }
  saveRow(uuid, row);
}

JsonDocument remote(const std::string& uuid) {
  JsonDocument row;
  deserializeJson(row, server.rows.at(uuid));
  return row;
}

int answer(const char* responsePath, const std::string& body) {
  FsFile file;
  if (!Storage.openFileForWrite("test", responsePath, file)) return -1;
  file.write(body.data(), body.size());
  file.close();
  return 200;
}

int put(const std::string& body, const char* responsePath) {
  ++server.puts;
  server.lastPut = body;
  JsonDocument request;
  if (deserializeJson(request, body)) return 400;
  JsonDocument reply;
  auto results = reply["results"].to<JsonArray>();
  for (JsonObject item : request["annotations"].as<JsonArray>()) {
    ++server.sentAnnotations;
    const std::string uuid = item["uuid"] | "";
    auto result = results.add<JsonObject>();
    result["uuid"] = uuid;
    if (uuid.size() != 36 || std::strcmp(item["book"] | "", BOOK_UUID) != 0 || item["device"]["id"].isNull()) {
      result["status"] = "rejected";
      result["error"] = "bad annotation";
      continue;
    }
    const bool known = server.rows.contains(uuid);
    if (known && !remote(uuid)["deleted"].isNull()) {
      result["status"] = "unchanged";
      continue;
    }
    if (!item["deleted"].isNull()) {
      JsonDocument row = known ? remote(uuid) : JsonDocument{};
      row["uuid"] = uuid;
      row["book"] = BOOK_UUID;
      row["kind"] = item["kind"];
      row["deleted"] = item["deleted"];
      saveRow(uuid, row);
      result["status"] = "deleted";
      continue;
    }
    if (known) {
      result["status"] = "unchanged";
      continue;
    }
    JsonDocument row;
    row.set(item);
    row["deleted"] = nullptr;
    if (server.placeOwn) row["locations"]["ebook"]["start"] = item["references"]["start"];
    saveRow(uuid, row);
    result["status"] = "created";
  }
  std::string text;
  serializeJson(reply, text);
  return answer(responsePath, text);
}

int changes(const std::string& query, const char* responsePath) {
  const auto value = [&](const char* name) {
    const auto at = query.find(name);
    return at == std::string::npos ? std::string{}
                                   : query.substr(at + std::strlen(name), query.find('&', at) - at - std::strlen(name));
  };
  EXPECT_EQ(value("book="), BOOK_UUID);
  const uint64_t since = std::stoull(value("since="));
  const size_t limit = std::stoul(value("limit="));
  std::map<uint64_t, std::string> newer;
  for (const auto& [uuid, rev] : server.revisions)
    if (rev > since) newer[rev] = uuid;
  JsonDocument reply;
  auto list = reply["annotations"].to<JsonArray>();
  uint64_t cursor = since;
  for (const auto& [rev, uuid] : newer) {
    if (list.size() == limit) break;
    list.add(remote(uuid));
    cursor = rev;
  }
  reply["cursor"] = std::to_string(cursor);
  reply["more"] = list.size() < newer.size();
  std::string text;
  serializeJson(reply, text);
  return answer(responsePath, text);
}

class StorytellerClippingSync : public ::testing::Test {
 protected:
  void SetUp() override {
    CLIPPINGS.unload();
    BOOKMARKS.unload();
    Storage.files.clear();
    server = {};
    testCredentials = {};
    testCredentials.server = "https://storyteller.test";
    testCredentials.storyteller = true;
    StorytellerClippings::forgetServer();
  }
  void TearDown() override {
    CLIPPINGS.unload();
    BOOKMARKS.unload();
    EXPECT_FALSE(Storage.files.contains("/.crosspoint/clipping-sync/storyteller.tmp"));
  }
  void load() { ASSERT_TRUE(CLIPPINGS.loadForBook(BOOK, "Moby-Dick", "Herman Melville", "epub")); }
  void addLocal(const char* text = "Call me Ishmael.") {
    load();
    ASSERT_EQ(CLIPPINGS.addClipping(2, 3, 4, 20, 5, 6, 7, "Loomings", 12, text, UINT16_MAX, 42),
              ClippingStore::AddResult::Added);
    CLIPPINGS.unload();
  }
  static void loadBookmarks(BookmarkStore& store) {
    ASSERT_TRUE(store.loadForBook(BOOK, "Moby-Dick", "Herman Melville", "epub"));
  }
  void addBookmark(const uint16_t spine, const float progress, const char* snippet) {
    BookmarkStore store;
    loadBookmarks(store);
    ASSERT_EQ(store.addBookmark(spine, progress, 0, "Loomings", UINT16_MAX, snippet), BookmarkStore::AddResult::Added);
    store.unload();
  }
  static size_t bookmarkCount() {
    BookmarkStore store;
    loadBookmarks(store);
    const size_t count = store.getBookmarks().size();
    store.unload();
    return count;
  }
  std::vector<std::string> bookmarkRows() {
    std::vector<std::string> uuids;
    for (const auto& entry : server.rows)
      if (std::strcmp(remote(entry.first)["kind"] | "", "bookmark") == 0) uuids.push_back(entry.first);
    return uuids;
  }
  JsonDocument onlyRow() {
    EXPECT_EQ(server.rows.size(), 1U);
    return remote(server.rows.begin()->first);
  }
};
}  // namespace

bool ReadingStatsDate::isValid() const { return true; }
uint32_t readingStatsDayIndex(const ReadingStatsDate&) { return 0; }
void SyncPending::SessionMarker::mark(const std::string&, uint8_t) {}
int StatsUploadClient::lastHttpCode = 0;

namespace StorytellerSync {
void deviceUrl(char* out, const size_t capacity) { snprintf(out, capacity, "http://reader.local/"); }
void formatTimestamp(const time_t seconds, char* out, const size_t capacity) {
  std::tm parts{};
  gmtime_r(&seconds, &parts);
  std::strftime(out, capacity, "%Y-%m-%dT%H:%M:%S.000Z", &parts);
}
Error findBook(const std::string&, const std::string&, const std::string&, char* uuid, char* format) {
  if (!server.knowsBook) return KOReaderSyncClient::BOOK_NOT_FOUND;
  std::strcpy(uuid, BOOK_UUID);
  std::strcpy(format, "ebook");
  return KOReaderSyncClient::OK;
}
int request(const char* method, const std::string& pathAndQuery, const std::string& body, const char* responsePath,
            size_t, Error& error) {
  error = KOReaderSyncClient::OK;
  if (server.offline) {
    error = KOReaderSyncClient::NETWORK_ERROR;
    return -1;
  }
  if (pathAndQuery == "/api/v2/server/capabilities")
    return answer(responsePath, server.annotations ? R"({"annotations":{"version":1}})" : R"({})");
  if (!server.annotations) return 404;
  if (std::strcmp(method, "PUT") == 0 && pathAndQuery == "/api/v3/annotations") return put(body, responsePath);
  if (std::strcmp(method, "GET") == 0 && pathAndQuery.starts_with("/api/v3/annotations/changes?"))
    return changes(pathAndQuery, responsePath);
  return 404;
}
int64_t parseIsoTimestamp(const char* value) {
  std::tm parts{};
  if (!value || !strptime(value, "%Y-%m-%dT%H:%M:%S", &parts)) return -1;
  return timegm(&parts);
}
}  // namespace StorytellerSync

TEST_F(StorytellerClippingSync, SendsAClippingAsAHighlightAndNeverAddsItTwice) {
  addLocal();
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Ok);
  const auto row = onlyRow();
  EXPECT_STREQ(row["kind"], "highlight");
  EXPECT_STREQ(row["format"], "ebook");
  EXPECT_STREQ(row["quote"], "Call me Ishmael.");
  EXPECT_STREQ(row["chapter"], "Loomings");
  EXPECT_STREQ(row["device"]["id"], "http://reader.local/");
  // The X3 names the chapter; the server finds the text in it.
  EXPECT_STREQ(row["references"]["start"][0], "#crengine(/body[1]/DocFragment[3]/body[1])");
  // Its UUID is the clipping's own sync id.
  std::string uuid = row["uuid"].as<std::string>();
  std::erase(uuid, '-');
  load();
  Clipping clip;
  std::string text, key;
  bool done = false;
  ASSERT_TRUE(ClippingStore::readForUpload(BOOK, 0, clip, text, done, &key));
  EXPECT_EQ(key.substr(16), uuid);
  CLIPPINGS.unload();

  // The server sends it back placed; the X3 keeps one copy with its layout.
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Ok);
  load();
  ASSERT_EQ(CLIPPINGS.clippingCount(), 1U);
  EXPECT_EQ(CLIPPINGS.clippingAt(0)->layoutSignature, 42U);
  EXPECT_EQ(server.rows.size(), 1U);
}

TEST_F(StorytellerClippingSync, ImportsHighlightsFromOtherDevicesIntoTheirChapter) {
  addRemote("6f1c1f0e-3a3c-4c55-9a59-0d7c1e1f0a11", "highlight", "Some years ago",
            "#crengine(/body[1]/DocFragment[5]/body[1]/p[1]/text()[1].14)");
  addRemote("6f1c1f0e-3a3c-4c55-9a59-0d7c1e1f0a12", "note", "never mind how long",
            "OEBPS/c.xhtml#crengine(/body/DocFragment[5]/body/p/text().30)");
  // Skipped: a bookmark, a note with no highlighted text, and a highlight the
  // server has not placed in this copy.
  addRemote("6f1c1f0e-3a3c-4c55-9a59-0d7c1e1f0a13", "bookmark", nullptr, "#crengine(/body[1]/DocFragment[5]/body[1])");
  addRemote("6f1c1f0e-3a3c-4c55-9a59-0d7c1e1f0a14", "note", nullptr, "#crengine(/body[1]/DocFragment[5]/body[1])");
  addRemote("6f1c1f0e-3a3c-4c55-9a59-0d7c1e1f0a15", "highlight", "not in this copy", nullptr);
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Ok);
  EXPECT_EQ(server.sentAnnotations, 0U);
  load();
  ASSERT_EQ(CLIPPINGS.clippingCount(), 2U);
  std::map<std::string, const Clipping*> imported;
  for (size_t i = 0; i < CLIPPINGS.clippingCount(); ++i) {
    std::string text;
    ASSERT_TRUE(CLIPPINGS.readClippingText(i, text));
    imported[text] = CLIPPINGS.clippingAt(i);
  }
  ASSERT_TRUE(imported.contains("Some years ago"));
  ASSERT_TRUE(imported.contains("never mind how long"));
  for (const auto& [text, clip] : imported) {
    EXPECT_EQ(clip->spineIndex, 4) << text;
    EXPECT_STREQ(clip->chapterTitle, "Loomings");
    EXPECT_EQ(clip->layoutSignature, 0U);
    EXPECT_NE(clip->timestamp, 0U);
  }
  CLIPPINGS.unload();

  // Imported highlights are not sent back, and a second sync adds nothing.
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Skipped);
  EXPECT_EQ(server.sentAnnotations, 0U);
  load();
  EXPECT_EQ(CLIPPINGS.clippingCount(), 2U);
}

TEST_F(StorytellerClippingSync, DeletionsGoBothWays) {
  addRemote("6f1c1f0e-3a3c-4c55-9a59-0d7c1e1f0a11", "highlight", "Some years ago",
            "#crengine(/body[1]/DocFragment[5]/body[1])");
  addLocal();
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Ok);
  load();
  ASSERT_EQ(CLIPPINGS.clippingCount(), 2U);
  // Delete the imported highlight here.
  size_t imported = 0;
  std::string text;
  for (size_t i = 0; i < CLIPPINGS.clippingCount(); ++i) {
    ASSERT_TRUE(CLIPPINGS.readClippingText(i, text));
    if (text == "Some years ago") imported = i;
  }
  ASSERT_TRUE(CLIPPINGS.removeClippingAt(imported));
  CLIPPINGS.unload();
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Ok);
  EXPECT_FALSE(remote("6f1c1f0e-3a3c-4c55-9a59-0d7c1e1f0a11")["deleted"].isNull());
  std::string id;
  bool done = false;
  ASSERT_TRUE(ClippingStore::readDeletionForUpload(BOOK, 0, id, done));
  EXPECT_TRUE(done);

  // Another device deletes the X3's own highlight.
  std::string own;
  for (const auto& entry : server.rows)
    if (remote(entry.first)["deleted"].isNull()) own = entry.first;
  ASSERT_FALSE(own.empty());
  JsonDocument row = remote(own);
  row["deleted"] = "2026-12-15T11:00:00.000Z";
  saveRow(own, row);
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Ok);
  load();
  EXPECT_FALSE(CLIPPINGS.hasClippings());
}

TEST_F(StorytellerClippingSync, UpstreamServerIsUnsupportedAndChangesNothing) {
  server.annotations = false;
  addLocal();
  EXPECT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Unsupported);
  EXPECT_EQ(server.puts, 0U);
  load();
  EXPECT_EQ(CLIPPINGS.clippingCount(), 1U);
}

TEST_F(StorytellerClippingSync, BookOutsideTheLibraryIsSkipped) {
  server.knowsBook = false;
  addLocal();
  EXPECT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Skipped);
  EXPECT_EQ(server.puts, 0U);
}

TEST_F(StorytellerClippingSync, OfflineSyncKeepsEverythingForNextTime) {
  addLocal();
  server.offline = true;
  EXPECT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Network);
  server.offline = false;
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Ok);
  EXPECT_EQ(server.rows.size(), 1U);
}

TEST_F(StorytellerClippingSync, ManyClippingsGoInSmallBatches) {
  load();
  for (unsigned i = 0; i < 40; ++i) {
    char text[64];
    snprintf(text, sizeof(text), "selection number %u with a few more words", i);
    ASSERT_EQ(CLIPPINGS.addClipping(2, i, i, 200, 0, 3, 4, "Loomings", i, text, UINT16_MAX, 42),
              ClippingStore::AddResult::Added);
  }
  CLIPPINGS.unload();
  ASSERT_EQ(StorytellerClippings::upload(BOOK, DOCUMENT), Result::Ok);
  EXPECT_EQ(server.rows.size(), 40U);
  EXPECT_GE(server.puts, 3U);
  EXPECT_LE(server.lastPut.size(), 4096U);
}

TEST_F(StorytellerClippingSync, SendsBookmarksWithTheirFirstWordsAndDeletesThem) {
  addBookmark(2, 0.25f, "Call me Ishmael.");
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Ok);
  auto rows = bookmarkRows();
  ASSERT_EQ(rows.size(), 1U);
  JsonDocument row = remote(rows[0]);
  EXPECT_STREQ(row["references"]["start"][0], "#crengine(/body[1]/DocFragment[3]/body[1])");
  EXPECT_STREQ(row["suffix"], "Call me Ishmael.");
  EXPECT_STREQ(row["chapter"], "Loomings");
  EXPECT_TRUE(row["quote"].isNull());

  // Sent once, and its own copy coming back is not added again.
  const unsigned puts = server.puts;
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Skipped);
  EXPECT_EQ(server.puts, puts);
  EXPECT_EQ(bookmarkCount(), 1U);

  // Deleted while the reader has the book open: the reader's copy is used.
  ASSERT_TRUE(BOOKMARKS.loadForBook(BOOK, "Moby-Dick", "Herman Melville", "epub"));
  ASSERT_TRUE(BOOKMARKS.removeBookmarkAt(0));
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Ok);
  EXPECT_FALSE(remote(rows[0])["deleted"].isNull());
  EXPECT_TRUE(BOOKMARKS.getBookmarks().empty());
  BOOKMARKS.unload();
  EXPECT_EQ(bookmarkCount(), 0U);
}

TEST_F(StorytellerClippingSync, BookmarkMadeAndDeletedBetweenSyncsIsNeverSent) {
  addBookmark(2, 0.25f, "Call me Ishmael.");
  {
    BookmarkStore store;
    loadBookmarks(store);
    ASSERT_TRUE(store.removeBookmarkAt(0));
    store.unload();
  }
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Skipped);
  EXPECT_EQ(server.puts, 0U);
}

TEST_F(StorytellerClippingSync, ImportsBookmarksFromOtherDevicesAndTheirDeletions) {
  addRemoteBookmark("7a1c1f0e-3a3c-4c55-9a59-0d7c1e1f0a12", "#crengine(/body[1]/DocFragment[5]/body[1])", 0.5f);
  // Not placed in this copy yet: left for a later sync.
  addRemoteBookmark("8b1c1f0e-3a3c-4c55-9a59-0d7c1e1f0a13", nullptr, 0);
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Ok);
  {
    BookmarkStore store;
    loadBookmarks(store);
    ASSERT_EQ(store.getBookmarks().size(), 1U);
    EXPECT_EQ(store.getBookmarks()[0].spineIndex, 4);
    EXPECT_FLOAT_EQ(store.getBookmarks()[0].progress, 0.5f);
    EXPECT_STREQ(store.getBookmarks()[0].chapterTitle, "The Carpet-Bag");
    store.unload();
  }
  // Nothing goes back, and a second sync adds nothing.
  EXPECT_EQ(server.puts, 0U);
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Skipped);
  EXPECT_EQ(server.puts, 0U);
  EXPECT_EQ(bookmarkCount(), 1U);

  JsonDocument row = remote("7a1c1f0e-3a3c-4c55-9a59-0d7c1e1f0a12");
  row["deleted"] = "2026-12-15T11:00:00.000Z";
  saveRow("7a1c1f0e-3a3c-4c55-9a59-0d7c1e1f0a12", row);
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Ok);
  EXPECT_EQ(bookmarkCount(), 0U);
}

TEST_F(StorytellerClippingSync, OfflineBookmarksWaitForTheNextSync) {
  addBookmark(1, 0.5f, "Whenever it is a damp, drizzly November");
  server.offline = true;
  EXPECT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Network);
  server.offline = false;
  ASSERT_EQ(StorytellerClippings::sync(BOOK, DOCUMENT), Result::Ok);
  EXPECT_EQ(bookmarkRows().size(), 1U);
}
