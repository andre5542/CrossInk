// Storyteller-fork additions to OpdsBookBrowserActivity: the Storyteller library
// menu, downloaded-book tracking, Download all and the background queue, covers,
// and opening downloaded books. Kept apart from the upstream file so rebasing
// on CrossInk touches as little shared code as possible.
#include <Arduino.h>
#include <FilePublication.h>
#include <FreeInkUIIcon.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <JsonFileReader.h>
#include <LibraryBuilder.h>
#include <Logging.h>
#include <Memory.h>
#include <OpdsFeedParser.h>
#include <OpdsSearchTemplate.h>
#include <OpenSearchDescParser.h>
#include <StorytellerSync.h>
#include <WiFi.h>
#include <ZipFile.h>
#include <strings.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "SilentRestart.h"
#include "activities/ActivityManager.h"
#include "activities/browser/OpdsBookBrowserActivity.h"
#include "activities/home/BookActions.h"
#include "network/HttpRequestDiagnostics.h"

namespace {
// Only Storyteller's plain ebook is downloaded: a read-aloud copy carries the
// whole narration (often hundreds of MB), too much for the reader's Wi-Fi and
// card, and an audiobook is not readable.
bool hasPlainEbook(const std::string& href) {
  std::string url = href;
  return StorytellerSync::keepEbookOnly(url);
}

}  // namespace
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/TouchHeaderBackButton.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "components/UIThemeTokens.h"
#include "components/UiAppHelpers.h"
#include "components/icons/listIcons.h"
#include "fontIds.h"
#include "network/HttpDownloader.h"
#include "network/HttpRedirectPolicy.h"
#include "storyteller/OpdsBrowserStorytellerDetail.h"
#include "storyteller/OpdsCoverCache.h"
#include "storyteller/OpdsDownloadQueue.h"
#include "sync/BookSyncFile.h"
#include "sync/SyncPending.h"
#include "util/BookCacheUtils.h"
#include "util/FolderBookIterator.h"
#include "util/OpdsDownloadFolder.h"
#include "util/OpdsFeedError.h"
#include "util/StringUtils.h"
#include "util/UrlUtils.h"

namespace fui = freeink::ui;

namespace {
#if CROSSINK_OPDS_COVERS
// The book's own record streams to the card and is read back through a
// filter, so its size (the ebook manifest makes it tens of KB) never reaches
// RAM. The cap only guards the card against a runaway reply.
constexpr char BOOK_RECORD_PATH[] = "/.crosspoint/opds_book.json";
constexpr size_t MAX_BOOK_RECORD_BYTES = 1024 * 1024;

enum class BookRecordResult : uint8_t { OK, FAILED, REFUSED };

BookRecordResult fetchBookRecord(const std::string& url, const OpdsServer& server,
                                 const std::vector<HttpDownloader::Header>* headers, const bool sendBasic,
                                 StorytellerBookInfo::Info& out, int& status) {
  status = 0;
  if (!Storage.ensureDirectoryExists("/.crosspoint")) return BookRecordResult::FAILED;
  FsFile file;
  if (!Storage.openFileForWrite("OPDS", BOOK_RECORD_PATH, file)) return BookRecordResult::FAILED;
  // authorizationOrigin is a view: the string must outlive the request.
  const std::string origin = UrlUtils::ensureProtocol(server.url);
  HttpDownloader::DownloadOptions options;
  options.transport = HttpDownloader::Transport::WOLFSSL;
  options.authorizationOrigin = origin;
  options.headers = headers;
  size_t received = 0;
  HttpRequestDiagnostics diagnostics;
  const auto result = HttpDownloader::streamUrl(
      url,
      [&file, &received](const uint8_t* data, const size_t len) {
        received += len;
        return received <= MAX_BOOK_RECORD_BYTES && file.write(data, len) == len;
      },
      nullptr, sendBasic ? server.username : std::string{}, sendBasic ? server.password : std::string{}, options,
      &diagnostics);
  file.close();
  status = diagnostics.status;
  if (result != HttpDownloader::OK) {
    Storage.remove(BOOK_RECORD_PATH);
    LOG_ERR("OPDS", "Book record failed (%d, HTTP %d, %u bytes): %s", static_cast<int>(result), diagnostics.status,
            static_cast<unsigned>(received), UrlUtils::forLog(url).c_str());
    appendDownloadLog("book info failed: result %d, HTTP %d, %u bytes, free %u, largest %u", static_cast<int>(result),
                      diagnostics.status, static_cast<unsigned>(received), static_cast<unsigned>(ESP.getFreeHeap()),
                      static_cast<unsigned>(ESP.getMaxAllocHeap()));
    // A server without this route, or an account without the right to read
    // records, answers every book the same way.
    return status == 401 || status == 403 || status == 404 || status == 405 ? BookRecordResult::REFUSED
                                                                            : BookRecordResult::FAILED;
  }
  if (!Storage.openFileForRead("OPDS", BOOK_RECORD_PATH, file)) return BookRecordResult::FAILED;
  JsonDocument filter;
  StorytellerBookInfo::buildFilter(filter);
  JsonDocument doc;
  serialization::JsonFileReader reader(file);
  const auto error = deserializeJson(doc, reader, DeserializationOption::Filter(filter));
  file.close();
  Storage.remove(BOOK_RECORD_PATH);
  if (error || reader.failed()) {
    LOG_ERR("OPDS", "Cannot read the book record (%u bytes): %s", static_cast<unsigned>(received),
            reader.failed() ? "card read failed" : error.c_str());
    appendDownloadLog("book info unreadable (%u bytes): %s", static_cast<unsigned>(received),
                      reader.failed() ? "card read failed" : error.c_str());
    return BookRecordResult::FAILED;
  }
  StorytellerBookInfo::fill(doc.as<JsonVariantConst>(), out);
  LOG_INF("OPDS", "Book record: %u bytes (free %u, largest %u)", static_cast<unsigned>(received),
          static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()));
  return BookRecordResult::OK;
}

// Storyteller takes Basic auth only on its OPDS routes (the catalog, covers,
// downloads); its JSON API, where the book record lives, answers Basic with
// 401. An account signed in with a password therefore asks for a bearer token
// first, the same one reading sync uses, kept in RAM for this boot.
BookRecordResult fetchBookRecordAuthorized(const std::string& url, const OpdsServer& server,
                                           const std::vector<HttpDownloader::Header>* headers,
                                           StorytellerBookInfo::Info& out) {
  int status = 0;
  if (!server.bearerToken.empty() || server.username.empty()) {
    return fetchBookRecord(url, server, headers, true, out, status);
  }
  for (const bool renew : {false, true}) {
    std::string token;
    const auto error = StorytellerSync::bearerToken(renew, token);
    if (error != KOReaderSyncClient::OK) {
      LOG_ERR("OPDS", "No Storyteller token for the book record (%d)", static_cast<int>(error));
      appendDownloadLog("book info sign-in failed: error %d, free %u, largest %u", static_cast<int>(error),
                        static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()));
      // A refused password stays refused; anything else (memory, network) may
      // pass on the next book.
      return error == KOReaderSyncClient::AUTH_FAILED ? BookRecordResult::REFUSED : BookRecordResult::FAILED;
    }
    const std::vector<HttpDownloader::Header> bearer{{"Authorization", "Bearer " + token}};
    const auto result = fetchBookRecord(url, server, &bearer, false, out, status);
    if (status != 401) return result;
    LOG_INF("OPDS", "Book record: token rejected%s", renew ? "" : "; signing in again");
  }
  return BookRecordResult::REFUSED;
}
#endif

// "1.2" or "14" (MB): tenths below 10 MB, whole numbers above.
void formatMegabytes(const uint32_t bytes, char* out, const size_t capacity) {
  const uint32_t tenths = static_cast<uint32_t>(static_cast<uint64_t>(bytes) * 10 / (1024 * 1024));
  if (tenths < 100) {
    snprintf(out, capacity, "%u.%u", static_cast<unsigned>(tenths / 10), static_cast<unsigned>(tenths % 10));
  } else {
    snprintf(out, capacity, "%u", static_cast<unsigned>(tenths / 10));
  }
}

// Size of the book in flight: "1.2 of 3.4 MB", or "1.2 MB" before the
// server has said how big it is. Empty before the first byte.
void formatQueueSize(const OpdsDownloadQueue& queue, char* out, const size_t capacity) {
  out[0] = '\0';
  const uint32_t done = queue.bytesDone();
  const uint32_t total = queue.bytesTotal();
  char doneText[12];
  formatMegabytes(done, doneText, sizeof(doneText));
  if (total > 0) {
    char totalText[12];
    formatMegabytes(total, totalText, sizeof(totalText));
    snprintf(out, capacity, tr(STR_DOWNLOAD_SIZE_MB_FORMAT), doneText, totalText);
  } else if (done > 0) {
    snprintf(out, capacity, tr(STR_DOWNLOAD_SIZE_SO_FAR_MB_FORMAT), doneText);
  }
}
}  // namespace

void OpdsBookBrowserActivity::buildStorytellerMenu() {
  clearEntries();
  // Catalog links are absolute so they resolve the same from any feed.
  const std::string& base = server.url;
  auto& queue = OpdsDownloadQueue::instance();
  char queueLabel[64] = {};
  if (queue.running()) {
    // Counts the book in flight, so the first book reads "1 of N".
    const int current = std::min<int>(queue.done() + queue.failed() + 1, queue.total());
    const int percent = queue.bookPercent();
    if (percent >= 0) {
      snprintf(queueLabel, sizeof(queueLabel), tr(STR_DOWNLOADS_PROGRESS_PERCENT_FORMAT), current,
               static_cast<int>(queue.total()), percent);
    } else {
      snprintf(queueLabel, sizeof(queueLabel), tr(STR_DOWNLOADS_PROGRESS_FORMAT), current,
               static_cast<int>(queue.total()));
    }
  } else if (const size_t left = queue.remaining()) {
    snprintf(queueLabel, sizeof(queueLabel), tr(STR_RESUME_DOWNLOADS_FORMAT), static_cast<int>(left));
  }
  // Second line of the queue row: which book, how big, and how fast, so a
  // large book (or a slow connection) is visible as such.
  char queueDetail[128] = {};
  if (queue.running()) {
    char title[64];
    queue.currentTitle(title, sizeof(title));
    char size[32];
    formatQueueSize(queue, size, sizeof(size));
    char speed[24] = {};
    if (const uint32_t rate = queue.bytesPerSecond()) {
      snprintf(speed, sizeof(speed), tr(STR_DOWNLOAD_SPEED_KBS_FORMAT), static_cast<unsigned>(rate / 1024));
    }
    size_t used = 0;
    for (const char* part :
         {static_cast<const char*>(title), static_cast<const char*>(size), static_cast<const char*>(speed)}) {
      if (!part[0] || used + 1 >= sizeof(queueDetail)) continue;
      const int n = snprintf(queueDetail + used, sizeof(queueDetail) - used, "%s%s", used ? " · " : "", part);
      if (n > 0) used = std::min(sizeof(queueDetail) - 1, used + static_cast<size_t>(n));
    }
  }
  if (queueLabel[0]) appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, queueLabel, queueDetail, QUEUE_HREF, ""});
  appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_SEARCH), "", STORYTELLER_SEARCH_HREF, ""});
  appendEntry(
      OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_STORYTELLER_CURRENTLY_READING), "", STORYTELLER_READING_HREF, ""});
  appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_STORYTELLER_RECENTLY_ADDED), "",
                        base + "/books?sort=createdAt&order=desc", ""});
  appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_STORYTELLER_ALL_BOOKS), "",
                        base + "/books?sort=title&order=asc", ""});
  appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_STORYTELLER_COLLECTIONS), "", base + "/collections", ""});
  // Storyteller's reading statuses (To read, Reading, Read), per user.
  appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_STORYTELLER_STATUS), "", base + "/statuses", ""});
  appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_LIBRARY_SERIES), "", base + "/series", ""});
  appendEntry(OpdsEntry{OpdsEntryType::NAVIGATION, tr(STR_STORYTELLER_AUTHORS), "", base + "/authors", ""});
  // The header search works from the menu without loading a feed first.
  searchTemplate = base + "/search?query={searchTerms}";
  searchBaseUrl = base;
  selectorIndex = 0;
  topIndex = 0;
  state = BrowserState::BROWSING;
  requestUpdate();
}

bool OpdsBookBrowserActivity::destinationPath(const OpdsEntry& book, std::string& path) const {
  if (!OpdsDownloadFolder::normalize(OpdsDownloadFolder::effective(server.downloadFolder, SETTINGS.opdsDownloadFolder),
                                     path)) {
    return false;
  }
  const std::string filename = StringUtils::sanitizeFilename(buildBookFilenameBase(book, server.filenameFormat));
  if (storytellerLibrary) {
    // The card's top folder is the default for OPDS downloads; a Storyteller
    // library gets its own folder there, split by letter.
    if (path.empty() || path == "/") path = STORYTELLER_FOLDER;
    path += '/';
    path += storytellerShard(filename);
  }
  if (path != "/") path += '/';
  path += filename;
  path += ".epub";
  return true;
}

bool OpdsBookBrowserActivity::legacyStorytellerPath(const OpdsEntry& book, std::string& path) const {
  // Where Storyteller downloads went before the letter folders.
  if (!OpdsDownloadFolder::normalize(OpdsDownloadFolder::effective(server.downloadFolder, SETTINGS.opdsDownloadFolder),
                                     path)) {
    return false;
  }
  if (path != "/") path += '/';
  path += StringUtils::sanitizeFilename(buildBookFilenameBase(book, server.filenameFormat));
  path += ".epub";
  return true;
}

void OpdsBookBrowserActivity::refreshMappedBooks() {
  if (!mapIndexOk) return;
  struct Added {
    OpdsBookBrowserActivity& self;
    bool full = false;
  } added{*this};
  const size_t before = mappedBooks.size();
  const size_t namesBefore = mappedNames.size();
  mapOffset = StorytellerSync::forEachMappedBook(
      mapOffset,
      [](const char* uuid, const char* format, const char* fileName, void* context) {
        auto& a = *static_cast<Added*>(context);
        if (a.full) return;
        if (!reserveOneMore(a.self.mappedBooks) || (*fileName && !reserveOneMore(a.self.mappedNames))) {
          LOG_ERR("OPDS", "Download index full at %u books; checking files instead",
                  static_cast<unsigned>(a.self.mappedBooks.size()));
          a.full = true;
          return;
        }
        const uint32_t book = mappedBookKey(uuid, format);
        a.self.mappedBooks.push_back(book);
        if (*fileName) a.self.mappedNames.push_back(NameOwner{foldedKey(fileName, std::strlen(fileName)), book});
      },
      &added);
  if (added.full) {
    mapIndexOk = false;
    std::vector<uint32_t>().swap(mappedBooks);
    std::vector<NameOwner>().swap(mappedNames);
    return;
  }
  // The visitor above grows both vectors through a void* context, which
  // cppcheck cannot follow.
  // cppcheck-suppress knownConditionTrueFalse
  if (mappedBooks.size() != before) {
    std::sort(mappedBooks.begin(), mappedBooks.end());
    mappedBooks.erase(std::unique(mappedBooks.begin(), mappedBooks.end()), mappedBooks.end());
  }
  // cppcheck-suppress knownConditionTrueFalse
  if (mappedNames.size() != namesBefore) {
    // Stable: for a name mapped more than once, the newest line stays last
    // and wins (a file saved again, or replaced, belongs to its newest book).
    std::stable_sort(mappedNames.begin(), mappedNames.end());
    auto out = mappedNames.begin();
    for (auto it = mappedNames.begin(); it != mappedNames.end();) {
      auto next = it + 1;
      while (next != mappedNames.end() && next->name == it->name) ++next;
      *out++ = *(next - 1);
      it = next;
    }
    mappedNames.erase(out, mappedNames.end());
  }
}

void OpdsBookBrowserActivity::noteMappedBook(const uint32_t book, const uint32_t name) {
  if (!mapIndexOk) return;
  // Reserve before searching: growing a vector moves it.
  if (!std::binary_search(mappedBooks.begin(), mappedBooks.end(), book) && reserveOneMore(mappedBooks)) {
    mappedBooks.insert(std::lower_bound(mappedBooks.begin(), mappedBooks.end(), book), book);
  }
  const NameOwner owner{name, book};
  auto named = std::lower_bound(mappedNames.begin(), mappedNames.end(), owner);
  if (named != mappedNames.end() && named->name == name) {
    named->book = book;
  } else if (reserveOneMore(mappedNames)) {
    mappedNames.insert(std::lower_bound(mappedNames.begin(), mappedNames.end(), owner), owner);
  }
}

bool OpdsBookBrowserActivity::nameTakenByAnotherBook(const OpdsEntry& book, const std::string& path) const {
  if (!storytellerLibrary || !mapIndexOk || mappedNames.empty()) return false;
  char uuid[40];
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN];
  if (!StorytellerSync::parseDownloadLink(book.href, uuid, format)) return false;
  const char* name = baseName(path);
  const NameOwner wanted{foldedKey(name, std::strlen(name)), 0};
  const auto owner = std::lower_bound(mappedNames.begin(), mappedNames.end(), wanted);
  return owner != mappedNames.end() && owner->name == wanted.name && owner->book != mappedBookKey(uuid, format);
}

bool OpdsBookBrowserActivity::bookPath(const OpdsEntry& book, std::string& path) const {
  if (!destinationPath(book, path)) return false;
  if (nameTakenByAnotherBook(book, path)) addBookTag(book.href, path);
  return true;
}

bool OpdsBookBrowserActivity::isMappedBook(const char* uuid, const char* format) const {
  return std::binary_search(mappedBooks.begin(), mappedBooks.end(), mappedBookKey(uuid, format));
}

bool OpdsBookBrowserActivity::isMappedBook(const OpdsEntry& entry) const {
  char uuid[40];
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN];
  return StorytellerSync::parseDownloadLink(entry.href, uuid, format) && isMappedBook(uuid, format);
}

void OpdsBookBrowserActivity::markDownloadedEntries() {
  // A book counts as downloaded when the sync map has it (every Storyteller
  // download is recorded there), so a page needs no file lookups. Opening it
  // checks the file; a deleted book then downloads again.
  downloaded.reset();
  queued.reset();
  failedRows.reset();
  queuedKeys.fill(0);
  if (server.useServerFilename) return;  // the name is only known after download
  refreshMappedBooks();
  // Queued rows are matched by book, not by file name: a different book with
  // the same title and author is not this one.
  std::vector<uint32_t> books(entryCount);
  std::bitset<OPDS_BROWSER_ENTRY_CAPACITY> missing;
  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  for (size_t i = 0; i < entryCount; ++i) {
    const auto& entry = entries[i];
    if (entry.type != OpdsEntryType::BOOK || entry.unsupportedAcquisition) continue;
    if (mapIndexOk && isMappedBook(entry)) {
      downloaded.set(i);
      continue;
    }
    std::string path;
    if (!mapIndexOk && bookPath(entry, path) && Storage.exists(path.c_str())) {
      downloaded.set(i);
      continue;
    }
    if (entry.href.empty()) continue;
    books[i] = bookKeyForUrl(UrlUtils::resolveReference(feedUrl, entry.href));
    missing.set(i);
  }
  if (missing.none()) return;
  auto& queue = OpdsDownloadQueue::instance();
  if (queue.remaining() > 0) markQueuedRows(books, missing);
  if (queue.holdsFailedBooks()) {
    // Nothing is running: what is left queued failed and waits for Resume.
    failedRows = queued;
  } else if (queue.running() && queue.failed() > 0) {
    markFailedRows(books, missing);
  }
}

void OpdsBookBrowserActivity::markQueuedRows(const std::vector<uint32_t>& books,
                                             const std::bitset<OPDS_BROWSER_ENTRY_CAPACITY>& missing) {
  // One pass over the queue marks every waiting row on this page.
  struct Marks {
    const std::vector<uint32_t>& books;
    const std::bitset<OPDS_BROWSER_ENTRY_CAPACITY>& missing;
    std::bitset<OPDS_BROWSER_ENTRY_CAPACITY>& queued;
    std::array<uint32_t, OPDS_BROWSER_ENTRY_CAPACITY>& keys;
  } marks{books, missing, queued, queuedKeys};
  OpdsDownloadQueue::instance().forEachQueued(
      [](const char* url, const size_t urlLength, const char*, size_t, void* context) {
        auto& m = *static_cast<Marks*>(context);
        const uint32_t book = bookKeyForUrl(std::string_view(url, urlLength));
        for (size_t i = 0; i < m.books.size(); ++i) {
          if (m.missing.test(i) && m.books[i] == book) {
            m.queued.set(i);
            m.keys[i] = OpdsDownloadQueue::keyFor(url, urlLength);
          }
        }
      },
      &marks);
}

void OpdsBookBrowserActivity::markFailedRows(const std::vector<uint32_t>& books,
                                             const std::bitset<OPDS_BROWSER_ENTRY_CAPACITY>& missing) {
  // Books that failed earlier in this run are no longer in the waiting part of
  // the queue; one pass over the failed list marks them so their rows say so.
  struct Marks {
    const std::vector<uint32_t>& books;
    const std::bitset<OPDS_BROWSER_ENTRY_CAPACITY>& missing;
    const std::bitset<OPDS_BROWSER_ENTRY_CAPACITY>& queued;
    std::bitset<OPDS_BROWSER_ENTRY_CAPACITY>& failed;
  } marks{books, missing, queued, failedRows};
  OpdsDownloadQueue::instance().forEachFailed(
      [](const char* url, const size_t urlLength, const char*, size_t, void* context) {
        auto& m = *static_cast<Marks*>(context);
        const uint32_t book = bookKeyForUrl(std::string_view(url, urlLength));
        for (size_t i = 0; i < m.books.size(); ++i) {
          if (m.missing.test(i) && !m.queued.test(i) && m.books[i] == book) m.failed.set(i);
        }
      },
      &marks);
}

int OpdsBookBrowserActivity::preferredCopy(const size_t index) const {
  const auto& entry = entries[index];
  if (entry.type != OpdsEntryType::BOOK || entry.unsupportedAcquisition || entry.indirect || entry.href.empty()) {
    return -1;
  }
  if (entry.id.empty() || isStorytellerEbookLink(entry.href)) return static_cast<int>(index);
  // Storyteller lists a book once per format under one id. A read-aloud EPUB
  // carries the whole narration (often hundreds of MB) and syncs no better.
  for (size_t j = 0; j < entryCount; ++j) {
    if (j != index && entries[j].type == OpdsEntryType::BOOK && entries[j].id == entry.id &&
        isStorytellerEbookLink(entries[j].href)) {
      return static_cast<int>(j);
    }
  }
  return static_cast<int>(index);
}

void OpdsBookBrowserActivity::refreshDownloadAllRow() {
  // Marks the page's downloaded and queued rows, then rebuilds its Download
  // all / Delete downloaded row from them; the selection stays on its row.
  for (size_t i = 0; i < entryCount; ++i) {
    if (entries[i].href != DOWNLOAD_ALL_HREF && entries[i].href != DELETE_DOWNLOADED_HREF) continue;
    {
      OpdsEntry gone;  // takes the row's strings and frees them
      std::swap(entries[i], gone);
    }
    for (size_t j = i + 1; j < entryCount; ++j) entries[j - 1] = std::move(entries[j]);
    entries[--entryCount] = OpdsEntry{};
    if (selectorIndex > static_cast<int>(i)) --selectorIndex;
    if (topIndex > static_cast<int>(i)) --topIndex;
    break;
  }
  markDownloadedEntries();
  const size_t before = entryCount;
  addDownloadAllRow();
  if (entryCount > before) {
    const int at = hasPrevPageRow ? 1 : 0;  // where addDownloadAllRow() puts it
    if (selectorIndex >= at) ++selectorIndex;
    if (topIndex > at) ++topIndex;
  }
  selectorIndex = std::clamp(selectorIndex, 0, std::max(0, static_cast<int>(entryCount) - 1));
}

void OpdsBookBrowserActivity::addDownloadAllRow() {
  // Author, collection and series lists hold only folders; their later pages
  // do too, so there is nothing to download from them.
  bool hasBooks = false;
  for (size_t i = 0; i < entryCount && !hasBooks; ++i) hasBooks = entries[i].type == OpdsEntryType::BOOK;
  if (!hasBooks) return;
  size_t missing = 0;
  size_t onReader = 0;  // books of this page on the card, for Delete downloaded
  for (size_t i = 0; i < entryCount; ++i) {
    if (preferredCopy(i) != static_cast<int>(i)) continue;  // not a book, or another copy of one
    if (downloaded.test(i)) ++onReader;
    if (!hasPlainEbook(entries[i].href)) continue;  // read-aloud or audio only: never downloaded
    bool onCard = downloaded.test(i) || queued.test(i);
    for (size_t j = 0; j < entryCount && !onCard; ++j) {
      onCard = j != i && entries[j].type == OpdsEntryType::BOOK && !entries[j].id.empty() &&
               entries[j].id == entries[i].id && (downloaded.test(j) || queued.test(j));
    }
    if (!onCard) ++missing;
  }
  // Download all takes this page's books: offer it whenever at least one of
  // them is neither on the card nor queued (a queued book must not hide the
  // row for the rest). With every book on the card, the row offers to delete
  // them instead (Delete all is also a long press on Download all).
  const bool deleteRow = missing < 1;
  if (deleteRow && onReader == 0) return;
  if (entryCount >= entryCapacity()) return;
  const size_t at = hasPrevPageRow ? 1 : 0;  // a previous-page row stays first
  for (size_t i = entryCount; i > at; --i) {
    entries[i] = std::move(entries[i - 1]);
    downloaded[i] = downloaded[i - 1];
    queued[i] = queued[i - 1];
    failedRows[i] = failedRows[i - 1];
    queuedKeys[i] = queuedKeys[i - 1];
  }
  char label[64];
  if (deleteRow) {
    snprintf(label, sizeof(label), tr(STR_DELETE_DOWNLOADED_FORMAT), static_cast<int>(onReader));
  } else {
    snprintf(label, sizeof(label), tr(STR_DOWNLOAD_ALL_FORMAT), static_cast<int>(missing));
  }
  entries[at] =
      OpdsEntry{OpdsEntryType::NAVIGATION, label, "", deleteRow ? DELETE_DOWNLOADED_HREF : DOWNLOAD_ALL_HREF, ""};
  downloaded[at] = false;
  queued[at] = false;
  failedRows[at] = false;
  queuedKeys[at] = 0;
  entryCount++;
}

bool OpdsBookBrowserActivity::queueBook(const OpdsEntry& book, const std::string& feedUrl, const bool chosen) {
  std::string path;
  if (!bookPath(book, path)) return false;
  // On the card already: the sync map says so (no directory scan per book).
  // Without the index, ask the card; a copy the map does not know about is
  // found by the worker (FILE_EXISTS) and mapped then.
  // A book the reader picked is queued regardless: it may be mapped but gone.
  if (!chosen && (mapIndexOk ? isMappedBook(book) : Storage.exists(path.c_str()))) return false;
  const std::string url = UrlUtils::resolveReference(feedUrl, book.href);
  const uint32_t key = bookKeyForUrl(url);
  const uint32_t pathKey = foldedKey(path);
  // Already waiting in the queue? And is its path taken by a different book
  // waiting there (same title and author)? Download all uses what it read
  // once per run; a picked book reads the queue file (one pass).
  bool waiting = false;
  bool pathTaken = false;
  if (!chosen) {
    waiting = std::binary_search(queuedBooks.begin(), queuedBooks.end(), key);
    const auto owner = std::lower_bound(queuedPaths.begin(), queuedPaths.end(), NameOwner{pathKey, 0});
    pathTaken = owner != queuedPaths.end() && owner->name == pathKey && owner->book != key;
  } else {
    struct Search {
      uint32_t book, path;
      bool waiting, pathTaken;
    } search{key, pathKey, false, false};
    OpdsDownloadQueue::instance().forEachQueued(
        [](const char* queuedUrl, const size_t urlLength, const char* queuedPath, const size_t pathLength,
           void* context) {
          auto& s = *static_cast<Search*>(context);
          const uint32_t book = bookKeyForUrl(std::string_view(queuedUrl, urlLength));
          if (book == s.book) {
            s.waiting = true;
          } else if (foldedKey(queuedPath, pathLength) == s.path) {
            s.pathTaken = true;
          }
        },
        &search);
    waiting = search.waiting;
    pathTaken = search.pathTaken;
  }
  if (waiting) return false;
  if (pathTaken) addBookTag(url, path);
  char uuid[40];
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN];
  if (!chosen && !pathTaken && !topFolderNames.empty()) {
    // Copied to the top folder by hand, or saved there before the letter
    // folders: keep that copy and record it, as picking the book does.
    std::string legacy;
    if (legacyStorytellerPath(book, legacy) && !nameTakenByAnotherBook(book, legacy) &&
        std::binary_search(topFolderNames.begin(), topFolderNames.end(),
                           foldedKey(baseName(legacy), std::strlen(baseName(legacy)))) &&
        Storage.exists(legacy.c_str())) {
      StorytellerSync::rememberDownload(url, legacy);
      noteMappedBook(key, foldedKey(baseName(legacy), std::strlen(baseName(legacy))));
      LOG_INF("OPDS", "Download all: %s is already in the top folder", legacy.c_str());
      return false;
    }
  }
  if (!chosen && mapIndexOk && StorytellerSync::parseDownloadLink(book.href, uuid, format) &&
      std::strcmp(format, "readaloud") == 0 && isMappedBook(uuid, "ebook")) {
    return false;  // the plain ebook of this book is on the card
  }
  // Storyteller names the read-aloud copy "<title> (readaloud)"; skip it when
  // the plain ebook is already on the card.
  static constexpr char SUFFIX[] = " (readaloud)";
  constexpr size_t SUFFIX_LEN = sizeof(SUFFIX) - 1;
  if (!chosen && book.title.size() > SUFFIX_LEN &&
      book.title.compare(book.title.size() - SUFFIX_LEN, SUFFIX_LEN, SUFFIX) == 0) {
    OpdsEntry plain;
    plain.title = book.title.substr(0, book.title.size() - SUFFIX_LEN);
    plain.author = book.author;
    std::string plainPath;
    if (!mapIndexOk && destinationPath(plain, plainPath) && Storage.exists(plainPath.c_str())) return false;
  }
  if (!OpdsDownloadQueue::instance().append(url, path, book.title)) return false;
  if (!chosen) {
    // Later pages of this run see it as queued too. Without room, a repeat
    // costs one request (the worker replaces the file with the same book).
    // Reserve first: growing the vector moves it, so search afterwards.
    if (reserveOneMore(queuedBooks)) {
      queuedBooks.insert(std::lower_bound(queuedBooks.begin(), queuedBooks.end(), key), key);
    }
    const NameOwner owner{foldedKey(path), key};
    if (reserveOneMore(queuedPaths)) {
      queuedPaths.insert(std::upper_bound(queuedPaths.begin(), queuedPaths.end(), owner), owner);
    }
  }
  return true;
}

void OpdsBookBrowserActivity::readTopFolderNames() {
  // One read of the top folder per Download all, instead of a lookup per
  // book (FAT reads a folder from its start to find a name).
  topFolderNames.clear();
  std::string folder;
  if (!OpdsDownloadFolder::normalize(OpdsDownloadFolder::effective(server.downloadFolder, SETTINGS.opdsDownloadFolder),
                                     folder)) {
    return;
  }
  if (folder.empty()) folder = "/";
  auto dir = Storage.open(folder.c_str());
  if (!dir || !dir.isDirectory()) {
    if (dir) dir.close();
    return;
  }
  // A FAT long name is at most 255 bytes; one buffer for the whole listing.
  char name[256];
  for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
    const size_t length = entry.getName(name, sizeof(name));
    const bool isFolder = entry.isDirectory();
    entry.close();
    if (isFolder || length == 0 || length >= sizeof(name) - 1 ||
        !FsHelpers::hasEpubExtension(std::string_view(name, length))) {
      continue;
    }
    if (!reserveOneMore(topFolderNames)) {
      LOG_ERR("OPDS", "Top folder list full at %u books", static_cast<unsigned>(topFolderNames.size()));
      break;
    }
    topFolderNames.push_back(foldedKey(name, length));
  }
  dir.close();
  std::sort(topFolderNames.begin(), topFolderNames.end());
  topFolderNames.erase(std::unique(topFolderNames.begin(), topFolderNames.end()), topFolderNames.end());
  LOG_INF("OPDS", "Download all: %u books in %s", static_cast<unsigned>(topFolderNames.size()), folder.c_str());
}

void OpdsBookBrowserActivity::startDownloadAll() {
  // Queues one copy of each book on the page shown that is not on the card.
  // Only this page: the books are already in the entry array, so nothing is
  // fetched. Walking every later page reloaded the list into the same array
  // and fetched the shown page again at the end, three or more catalog
  // requests on a heap the download queue was about to share; on an X3 that
  // ended in "Failed to fetch feed" on 23- and 40-book collections.
  if (!entries || entryCount == 0) return;
  size_t added = 0;
  size_t noEbook = 0;  // books with only a read-aloud or audio copy, skipped
  bool queueFull = false;
  refreshMappedBooks();
  queuedBooks.clear();
  queuedPaths.clear();
  OpdsDownloadQueue::instance().forEachQueued(
      [](const char* url, const size_t urlLength, const char* path, const size_t pathLength, void* context) {
        auto& self = *static_cast<OpdsBookBrowserActivity*>(context);
        // A path left out only costs one request: the worker finds the file.
        if (!reserveOneMore(self.queuedBooks) || !reserveOneMore(self.queuedPaths)) return;
        const uint32_t book = bookKeyForUrl(std::string_view(url, urlLength));
        self.queuedBooks.push_back(book);
        self.queuedPaths.push_back(NameOwner{foldedKey(path, pathLength), book});
      },
      this);
  std::sort(queuedBooks.begin(), queuedBooks.end());
  std::stable_sort(queuedPaths.begin(), queuedPaths.end());
  if (storytellerLibrary) readTopFolderNames();
  // The same base markDownloadedEntries() resolves links against, so a queued
  // book's key matches its row.
  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  for (size_t i = 0; i < entryCount; ++i) {
    if (preferredCopy(i) != static_cast<int>(i)) continue;  // not a book, or another copy of one
    const auto& book = entries[i];
    if (!hasPlainEbook(book.href)) {
      LOG_INF("OPDS", "Download all: no plain ebook for %s", book.title.c_str());
      ++noEbook;
      continue;
    }
    if (OpdsDownloadQueue::instance().remaining() >= DOWNLOAD_ALL_MAX_QUEUED) {
      LOG_ERR("OPDS", "Download all: the queue is full");
      queueFull = true;
      break;
    }
    if (queueBook(book, feedUrl)) ++added;
  }
  std::vector<uint32_t>().swap(queuedBooks);
  std::vector<NameOwner>().swap(queuedPaths);
  std::vector<uint32_t>().swap(topFolderNames);
  LOG_INF("OPDS", "Download all queued %u books of this page", static_cast<unsigned>(added));
  {
    // Badge the queued rows and recount the Download all row in place.
    RenderLock lock;
    refreshDownloadAllRow();
    state = BrowserState::BROWSING;
  }
  requestUpdate();
  if (OpdsDownloadQueue::instance().remaining() > 0) startQueue();
  if (queueFull) {
    char body[192];
    snprintf(body, sizeof(body), tr(STR_DOWNLOAD_ALL_QUEUE_FULL_FORMAT), static_cast<int>(added));
    auto dialog = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_DOWNLOAD_ALL_STOPPED), body);
    if (!dialog) {
      LOG_ERR("OPDS", "Cannot allocate the Download all notice");
      return;
    }
    dialog->setSingleOption();  // nothing to retry: the queue has no room
    startActivityForResult(std::move(dialog), [this](const ActivityResult&) { requestUpdate(); });
    return;
  }
  if (noEbook > 0) showSkippedNoEbook(noEbook);
}

namespace {
// A downloaded book's file and everything the reader keeps about it (cache,
// pending sync, recent list). Used by Delete downloaded and by deleting one book.
bool deleteDownloadedFile(const std::string& path) {
  BookActions::clearFileMetadata(path);
  if (!Storage.remove(path.c_str())) {
    LOG_ERR("OPDS", "Delete downloaded: could not delete %s", path.c_str());
    return false;
  }
  SyncPending::removePath(path);
  BookSyncFile::onDeleted(path);
  RECENT_BOOKS.removeByPath(path);
  LOG_INF("OPDS", "Deleted %s", path.c_str());
  return true;
}
}  // namespace

bool OpdsBookBrowserActivity::walkDownloadedBooks(const bool remove, size_t& count) {
  // The page shown, as Download all (its books are already loaded). Only
  // books listed here are looked at, and only files the reader saved for
  // them (the download record or the name it would use) are deleted, plus
  // books that sync matched to this list's books (found by name below).
  count = 0;
  loadCancelled = false;
  if (!ensureEntryBuffer()) return false;
  if (entryCount == 0) return false;
  refreshMappedBooks();
  bool ok = true;
  std::vector<std::string> forgotten;
  // Mapped books of this list that are not where downloads go: the reader
  // already had them (sync matched them by title), so they live in a folder
  // of the reader's own. Only their file names are known.
  std::vector<std::string> elsewhere;
  auto deleteBook = [](const std::string& path) { return deleteDownloadedFile(path); };
  {
    // Only the page shown, as Download all: its books are already loaded.
    const size_t entriesOnPage = entryCount;
    forgotten.clear();
    for (size_t i = 0; i < entriesOnPage; ++i) {
      const auto& entry = entries[i];
      if (entry.type != OpdsEntryType::BOOK || entry.unsupportedAcquisition) continue;
      if (mapIndexOk && !isMappedBook(entry)) continue;  // never downloaded by this reader
      std::string path;
      if (!findDownloadedPath(entry, path)) {
        std::string name;
        if (mappedFileName(entry, name) && std::find(elsewhere.begin(), elsewhere.end(), name) == elsewhere.end() &&
            reserveOneMore(elsewhere)) {
          elsewhere.push_back(std::move(name));
        }
        continue;
      }
      // Formats of one book can resolve to the same file.
      if (std::find(forgotten.begin(), forgotten.end(), path) != forgotten.end()) continue;
      if (remove && !deleteBook(path)) continue;
      if (!reserveOneMore(forgotten)) break;
      forgotten.push_back(std::move(path));
      ++count;
    }
    if (remove && !forgotten.empty()) {
      // The download record names files by their base name.
      for (auto& path : forgotten) {
        const size_t slash = path.rfind('/');
        if (slash != std::string::npos) path.erase(0, slash + 1);
      }
      StorytellerSync::forgetDownloads(forgotten);
    }
  }
  if (ok && !elsewhere.empty()) {
    std::vector<std::string> found;
    std::vector<std::string> foundNames;  // as the record spells them (the card may differ in case)
    if (!findBooksElsewhere(elsewhere, found, foundNames)) return false;
    forgotten.clear();
    for (size_t i = 0; i < found.size(); ++i) {
      if (remove && !deleteBook(found[i])) continue;
      ++count;
      if (remove && reserveOneMore(forgotten)) forgotten.push_back(std::move(foundNames[i]));
    }
    if (remove) {
      // Names left in `elsewhere` are on no folder of the card: the record is
      // stale (the file was deleted or moved off the card). Forget those too,
      // so the list stops calling them downloaded.
      for (auto& name : elsewhere) {
        if (reserveOneMore(forgotten)) forgotten.push_back(std::move(name));
      }
      if (!forgotten.empty()) StorytellerSync::forgetDownloads(forgotten);
    }
  }
  if (remove) {
    // The record changed: rebuild the index of downloaded books from scratch.
    std::vector<uint32_t>().swap(mappedBooks);
    std::vector<NameOwner>().swap(mappedNames);
    mapOffset = 0;
    mapIndexOk = true;
    library::invalidateLibraryIndex();
  }
  return ok;
}

bool OpdsBookBrowserActivity::mappedFileName(const OpdsEntry& book, std::string& name) const {
  struct Lookup {
    const char* uuid;
    const char* format;
    std::string fileName;
  } lookup{nullptr, nullptr, {}};
  char uuid[40];
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN];
  name.clear();
  if (!StorytellerSync::parseDownloadLink(book.href, uuid, format)) return false;
  lookup.uuid = uuid;
  lookup.format = format;
  StorytellerSync::forEachMappedBook(
      0,
      [](const char* mappedUuid, const char* mappedFormat, const char* fileName, void* context) {
        auto& l = *static_cast<Lookup*>(context);
        if (*fileName && std::strcmp(mappedUuid, l.uuid) == 0 && std::strcmp(mappedFormat, l.format) == 0) {
          l.fileName = fileName;  // the newest line wins
        }
      },
      &lookup);
  name = std::move(lookup.fileName);
  return !name.empty();
}

bool OpdsBookBrowserActivity::findBooksElsewhere(std::vector<std::string>& names, std::vector<std::string>& found,
                                                 std::vector<std::string>& foundNames) {
  // One pass over the card's folders (hidden ones skipped), matching file
  // names the way FAT does, without regard to ASCII case. The first file with
  // a name is the one taken; the name is then done.
  {
    RenderLock lock;
    state = BrowserState::LOADING;
    statusMessage = tr(STR_LOADING);
  }
  requestUpdate();
  auto walk = makeUniqueNoThrow<FolderBookIterator>(std::string("/"));
  if (!walk) {
    LOG_ERR("OPDS", "Cannot allocate the folder walk");
    return false;
  }
  std::string path;
  unsigned steps = 0;
  while (!names.empty()) {
    if (++steps % 16 == 0 && pollLoading()) {
      LOG_INF("OPDS", "Delete downloaded: folder search stopped by Back");
      return false;
    }
    const auto result = walk->next(path);
    if (result == FolderBookIterator::Result::Done) break;
    if (result == FolderBookIterator::Result::Error) {
      LOG_ERR("OPDS", "Delete downloaded: the folder search failed");
      return false;
    }
    if (result != FolderBookIterator::Result::Book) continue;
    const char* base = baseName(path);
    const auto match = std::find_if(names.begin(), names.end(),
                                    [base](const std::string& name) { return strcasecmp(name.c_str(), base) == 0; });
    if (match == names.end()) continue;
    LOG_INF("OPDS", "Delete downloaded: %s is in a folder of its own: %s", base, path.c_str());
    if (!reserveOneMore(found) || !reserveOneMore(foundNames)) return false;
    found.push_back(path);
    foundNames.push_back(std::move(*match));
    names.erase(match);
  }
  return true;
}

void OpdsBookBrowserActivity::confirmDeleteDownloaded() {
  // Notices have one button: a second OK only looked like a choice.
  auto showNotice = [this](const char* heading, const char* body) {
    auto dialog = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, heading, body);
    if (!dialog) return;
    dialog->setSingleOption();
    startActivityForResult(std::move(dialog), [this](const ActivityResult&) { requestUpdate(); });
  };
  if (OpdsDownloadQueue::instance().running()) {
    // A book in flight could be the one being deleted.
    showNotice(tr(STR_DELETE_DOWNLOADED_STOP_FIRST), "");
    return;
  }
  size_t count = 0;
  // Counting reads the page in memory (and, for books sync matched in other
  // folders, the card), so the list stays loaded: no reload needed.
  const bool counted = walkDownloadedBooks(false, count);
  const bool stopped = loadCancelled;
  {
    RenderLock lock;
    state = BrowserState::BROWSING;
  }
  requestUpdate();
  if (stopped || !counted) return;  // Back during the folder search, or an empty page
  if (count == 0) {
    showNotice(tr(STR_DELETE_DOWNLOADED_NONE), "");
    return;
  }
  char heading[64];
  if (count == 1) {
    snprintf(heading, sizeof(heading), "%s", tr(STR_DELETE_DOWNLOADED_CONFIRM_ONE));
  } else {
    snprintf(heading, sizeof(heading), tr(STR_DELETE_DOWNLOADED_CONFIRM_FORMAT), static_cast<int>(count));
  }
  auto dialog = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, heading, tr(STR_DELETE_DOWNLOADED_BODY));
  if (!dialog) {
    LOG_ERR("OPDS", "Cannot allocate the Delete downloaded dialog");
    return;
  }
  dialog->setOptionLabels(StrId::STR_CANCEL, StrId::STR_DELETE);
  startActivityForResult(std::move(dialog), [this, showNotice](const ActivityResult& result) {
    if (result.isCancelled) {
      requestUpdate();
      return;
    }
    size_t deleted = 0;
    const bool ok = walkDownloadedBooks(true, deleted);
    const bool stopped = loadCancelled;
    LOG_INF("OPDS", "Delete downloaded: %u books deleted%s", static_cast<unsigned>(deleted),
            ok ? "" : (stopped ? " (stopped by Back)" : " (a page failed)"));
    showLoadingBeforeFetch();
    fetchFeed(currentPath);
    char body[64];
    if (deleted == 1) {
      snprintf(body, sizeof(body), "%s", tr(STR_DELETE_DOWNLOADED_DONE_ONE));
    } else {
      snprintf(body, sizeof(body), tr(STR_DELETE_DOWNLOADED_DONE_FORMAT), static_cast<int>(deleted));
    }
    if (ok) {
      showNotice(body, "");
    } else {
      showNotice(stopped ? tr(STR_DELETE_DOWNLOADED_STOPPED_BY_BACK) : tr(STR_DELETE_DOWNLOADED_STOPPED), body);
    }
  });
}

void OpdsBookBrowserActivity::showSkippedNoEbook(const size_t count) {
  RenderLock lock;
  if (state != BrowserState::BROWSING) return;  // the list did not reload; its error shows instead
  char heading[64];
  snprintf(heading, sizeof(heading), tr(STR_DOWNLOAD_ALL_SKIPPED_FORMAT), static_cast<int>(count));
  auto dialog = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, heading, tr(STR_DOWNLOAD_ALL_NO_EBOOK));
  if (!dialog) {
    LOG_ERR("OPDS", "Cannot allocate the skipped-books notice");
    return;
  }
  dialog->setSingleOption();
  startActivityForResult(std::move(dialog), [this](const ActivityResult&) { requestUpdate(); });
}

void OpdsBookBrowserActivity::startQueue() {
  auto& queue = OpdsDownloadQueue::instance();
  if (queue.running()) return;
  linkExpiredShown = false;
  bool started = queue.start(server);
  if (!started && queue.remaining() > 0) {
    // The worker's stack needs one free 10 KB block. On the C3 the covers and
    // the catalog's kept-alive connection can leave none: free both (covers
    // reload from the SD cache, the connection reopens) and try once more.
    LOG_ERR("OPDS", "Download queue did not start; freeing covers and the catalog connection");
    catalogClient.reset();
#if CROSSINK_OPDS_COVERS
    {
      RenderLock lock;
      resetCovers();
      coverPixels.reset();
    }
#endif
    started = queue.start(server);
  }
  shownQueueRunning = !queue.running();  // force pollQueue() to refresh
  if (started || queue.remaining() == 0) return;
  // Say so instead of leaving every book on "Queued" with nothing moving.
  LOG_ERR("OPDS", "Download queue did not start");
  // The numbers make a report from the device diagnosable without a serial log.
  char body[192];
  snprintf(body, sizeof(body), tr(STR_DOWNLOADS_START_FAILED_BODY_FORMAT),
           static_cast<int>(ESP.getMaxAllocHeap() / 1024), static_cast<int>(ESP.getFreeHeap() / 1024),
           static_cast<int>(OpdsDownloadQueue::TASK_STACK_BYTES / 1024));
  auto dialog = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_DOWNLOADS_START_FAILED), body);
  if (!dialog) return;
  dialog->setOptionLabels(StrId::STR_CANCEL, StrId::STR_RETRY);
  startActivityForResult(std::move(dialog), [this](const ActivityResult& result) {
    if (!result.isCancelled) {
      startQueue();
    } else {
      RenderLock lock;
      if (currentPath.empty()) buildStorytellerMenu();
    }
    requestUpdate();
  });
}

void OpdsBookBrowserActivity::pollQueue() {
  auto& queue = OpdsDownloadQueue::instance();
  const bool running = queue.running();
  if (!running && !linkExpiredShown && queue.authRejected() && linkedAccount()) {
    // The run stopped on an expired link (it can end before the first poll).
    // The books stay queued; Resume works once the reader is linked again.
    linkExpiredShown = true;
    RenderLock lock;
    if (state == BrowserState::BROWSING || state == BrowserState::DESCRIPTION) {
      state = BrowserState::ERROR;
      errorMessage = tr(STR_STORYTELLER_LINK_EXPIRED);
      requestUpdate();
    }
    return;
  }
  const uint32_t generation = queue.generation();
  // The book in flight and its progress count as changes too, so the screen
  // shows a download moving (10% steps; each redraw is an e-ink update).
  const uint32_t book = running ? queue.currentBook() : 0;
  const int percent = running ? queue.bookPercent() : -1;
  const int percentStep = percent < 0 ? -1 : percent / 10;
  if (running == shownQueueRunning && generation == shownQueueGeneration && book == shownQueueBook &&
      percentStep == shownQueuePercentStep) {
    return;
  }
  // Start, stop and finish show at once; progress waits for a quiet moment.
  const unsigned long now = millis();
  if (running == shownQueueRunning &&
      (now - queueRefreshedMs < QUEUE_REFRESH_MS || now - lastInputMs < INPUT_IDLE_MS)) {
    return;
  }
  queueRefreshedMs = now;
  shownQueueRunning = running;
  shownQueueBook = book;
  shownQueuePercentStep = percentStep;
  const bool listChanged = generation != shownQueueGeneration;
  shownQueueGeneration = generation;
  RenderLock lock;
  if (state != BrowserState::BROWSING) {
    requestUpdate();
    return;
  }
  if (currentPath.empty()) {
    const int keep = selectorIndex;
    buildStorytellerMenu();
    selectorIndex = std::clamp(keep, 0, static_cast<int>(entryCount) - 1);
  } else if (listChanged || !running) {
    // Progress alone only redraws the badge and header. A finished book can
    // turn the page's Download all row into Delete downloaded (or drop it).
    refreshDownloadAllRow();
  }
  requestUpdate();
}

const char* OpdsBookBrowserActivity::headerText() {
  const char* name = !server.name.empty() ? server.name.c_str() : tr(STR_OPDS_BROWSER);
  const auto& queue = OpdsDownloadQueue::instance();
  if (!storytellerLibrary || !queue.running()) {
    // A long list shows which part of it this page is: "51-100 of 1000".
    if (state != BrowserState::BROWSING || (!hasPrevPageRow && !hasNextPageRow) || pageItems == 0) return name;
    const auto first = static_cast<unsigned long>(pageFirstItem + 1);
    // A server page cut into parts here spans one part (fullPageItems).
    auto last = static_cast<unsigned long>(pageFirstItem + (serverPageSize ? fullPageItems : pageItems));
    if (serverPageSize && feedTotal >= 0) last = std::min(last, static_cast<unsigned long>(feedTotal));
    char range[32];
    if (feedTotal >= 0 && static_cast<unsigned long>(feedTotal) >= last) {
      snprintf(range, sizeof(range), tr(STR_OPDS_PAGE_RANGE_OF_FORMAT), first, last,
               static_cast<unsigned long>(feedTotal));
    } else {
      snprintf(range, sizeof(range), tr(STR_OPDS_PAGE_RANGE_FORMAT), first, last);
    }
    snprintf(headerTitle.data(), headerTitle.size(), "%s  %s", name, range);
    return headerTitle.data();
  }
  const unsigned total = queue.total();
  const unsigned current = std::min<unsigned>(queue.done() + queue.failed() + 1, total);
  // The header has room for the position and size, not the server's name too.
  (void)name;
  char size[32];
  formatQueueSize(queue, size, sizeof(size));
  if (size[0]) {
    snprintf(headerTitle.data(), headerTitle.size(), "%u/%u · %s", current, total, size);
  } else {
    snprintf(headerTitle.data(), headerTitle.size(), "%u/%u", current, total);
  }
  return headerTitle.data();
}

#if CROSSINK_OPDS_COVERS
void OpdsBookBrowserActivity::resetCovers() {
  coverEntry.fill(-1);
  coverFailed.reset();
  coversDirty = false;
  listHasBooks = false;
  // The description cover names an entry by index; a new list reuses them.
  descriptionCoverFor = -1;
  descriptionCoverTried = -1;
  descriptionInfoFor = -1;
  descriptionInfoTried = -1;
}

bool OpdsBookBrowserActivity::descriptionCoverWanted() const {
  if (!storytellerLibrary || coversOff || !entries || selectorIndex < 0 ||
      selectorIndex >= static_cast<int>(entryCount) || descriptionCoverTried == selectorIndex) {
    return false;
  }
  const auto& book = entries[selectorIndex];
  return book.type == OpdsEntryType::BOOK && !book.thumbnailHref.empty();
}

void OpdsBookBrowserActivity::releaseDescriptionCover() {
  RenderLock lock;
  descriptionCoverPixels.reset();
  descriptionCoverFor = -1;
  descriptionInfo.reset();
  descriptionInfoFor = -1;
}

bool OpdsBookBrowserActivity::descriptionInfoWanted() const {
  if (!storytellerLibrary || descriptionInfoOff || !entries || selectorIndex < 0 ||
      selectorIndex >= static_cast<int>(entryCount) || descriptionInfoTried == selectorIndex) {
    return false;
  }
  const auto& book = entries[selectorIndex];
  char uuid[37];
  return book.type == OpdsEntryType::BOOK && StorytellerBookInfo::uuidFromEntryId(book.id, uuid);
}

// An account signed in with a password needs a bearer token for the book
// record. Signing in opens its own TLS session, which on the C3 fits only
// before the cover's buffer is held, so it runs first, once per visit; the
// token then stays in RAM for this boot (StorytellerSync keeps it for sync).
void OpdsBookBrowserActivity::pumpDescriptionToken() {
  if (descriptionTokenTried || !server.bearerToken.empty() || server.username.empty()) return;
  if (!descriptionInfoWanted() || descriptionInfoFor == selectorIndex) return;
  if (millis() - lastInputMs < DESCRIPTION_COVER_IDLE_MS) return;
  if (ESP.getMaxAllocHeap() < DESCRIPTION_COVER_MIN_BLOCK) {
    LOG_INF("OPDS", "Closing the catalog connection to sign in (largest block %u)",
            static_cast<unsigned>(ESP.getMaxAllocHeap()));
    catalogClient.reset();
  }
  bool busy = false;
  const auto error = [&] {
    OpdsDownloadQueue::NetworkGuard guard{OpdsDownloadQueue::NetworkGuard::NoWait{}};
    busy = guard.busy();
    std::string token;
    return busy ? KOReaderSyncClient::NETWORK_ERROR : StorytellerSync::bearerToken(false, token);
  }();
  if (busy) return;  // a book is downloading: try once it is done
  descriptionTokenTried = true;
  if (error == KOReaderSyncClient::OK) return;
  LOG_ERR("OPDS", "No Storyteller token for book facts (%d)", static_cast<int>(error));
  appendDownloadLog("book info sign-in failed: error %d, free %u, largest %u", static_cast<int>(error),
                    static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()));
  if (error == KOReaderSyncClient::AUTH_FAILED) {
    RenderLock lock;
    descriptionInfoOff = true;
  }
}

void OpdsBookBrowserActivity::pumpDescriptionInfo() {
  if (!descriptionInfoWanted() || descriptionInfoFor == selectorIndex) return;
  // The cover first: the page is laid out around it and it is the slower fetch.
  if (descriptionCoverWanted() && descriptionCoverFor != selectorIndex) return;
  // A request holds the loop for a round trip: wait until the buttons rest.
  if (millis() - lastInputMs < DESCRIPTION_COVER_IDLE_MS) return;
  const int target = selectorIndex;
  char uuid[37];
  StorytellerBookInfo::uuidFromEntryId(entries[target].id, uuid);
  // The catalog is <base>/opds/v1 (StorytellerLibrary::makeServer); the
  // record sits beside it, under the same base, at /api/v2/books/<uuid>.
  std::string url = UrlUtils::ensureProtocol(server.url);
  constexpr std::string_view CATALOG = "/opds/v1";
  if (url.size() >= CATALOG.size() && std::string_view(url).substr(url.size() - CATALOG.size()) == CATALOG) {
    url.resize(url.size() - CATALOG.size());
  }
  url.append("/api/v2/books/").append(uuid);
  if (ESP.getMaxAllocHeap() < DESCRIPTION_COVER_MIN_BLOCK) {
    LOG_INF("OPDS", "Closing the catalog connection for a book record (largest block %u)",
            static_cast<unsigned>(ESP.getMaxAllocHeap()));
    catalogClient.reset();
  }
  if (!descriptionInfo) {
    auto info = makeUniqueNoThrow<StorytellerBookInfo::Info>();
    if (!info) {
      LOG_ERR("OPDS", "Cannot allocate the book facts (%u bytes)",
              static_cast<unsigned>(sizeof(StorytellerBookInfo::Info)));
      descriptionInfoTried = static_cast<int16_t>(target);
      return;
    }
    RenderLock lock;
    descriptionInfo = std::move(info);
  }
  bool busy = false;
  // descriptionInfoFor is not target here, so render() does not read the
  // struct while it is filled.
  const auto result = [&] {
    OpdsDownloadQueue::NetworkGuard guard{OpdsDownloadQueue::NetworkGuard::NoWait{}};
    busy = guard.busy();
    return busy ? BookRecordResult::FAILED
                : fetchBookRecordAuthorized(url, server, authHeaders.get(), *descriptionInfo);
  }();
  if (busy) return;  // a book is downloading: try once it is done
  {
    RenderLock lock;
    if (result == BookRecordResult::REFUSED) {
      LOG_INF("OPDS", "Book facts off for this visit (the server refused a book record)");
      descriptionInfoOff = true;
    }
    if (state != BrowserState::DESCRIPTION || selectorIndex != target) return;  // moved on meanwhile
    if (result == BookRecordResult::OK && !StorytellerBookInfo::empty(*descriptionInfo)) {
      descriptionInfoFor = static_cast<int16_t>(target);
    } else {
      descriptionInfoTried = static_cast<int16_t>(target);
    }
  }
  requestUpdate();
}

bool OpdsBookBrowserActivity::descriptionInfoLine(const size_t index, char* out, const size_t size) const {
  if (!descriptionInfo || descriptionInfoFor != selectorIndex || size == 0) return false;
  const auto& info = *descriptionInfo;
  // Joins two parts with " · "; an empty part drops out.
  const auto join = [out, size](const char* a, const char* b) {
    snprintf(out, size, "%s%s%s", a, *a && *b ? " \xC2\xB7 " : "", b);
  };
  // Lines are built one at a time into `out`, so a render needs one line's
  // buffer rather than the whole list. Most useful first: where the reader
  // stands, what a download costs, then where the book belongs.
  size_t found = 0;
  for (int field = 0; field < 6; ++field) {
    out[0] = '\0';
    switch (field) {
      case 0: {
        // "Read" already says 100%, and 0% says nothing beside "To read".
        char percent[8] = "";
        const bool finished = info.percent >= 100 || strcasecmp(info.status, "Read") == 0;
        if (info.percent > 0 && !finished) snprintf(percent, sizeof(percent), "%d%%", info.percent);
        join(info.status, percent);
        break;
      }
      case 1: {
        char sizeText[24] = "";
        if (info.fileSizeBytes) {
          char megabytes[12];
          // A book under 0.1 MB still shows as 0.1, not 0.0.
          constexpr uint32_t TENTH_MB = 1024 * 1024 / 10 + 1;
          formatMegabytes(std::max(info.fileSizeBytes, TENTH_MB), megabytes, sizeof(megabytes));
          snprintf(sizeText, sizeof(sizeText), tr(STR_DOWNLOAD_SIZE_SO_FAR_MB_FORMAT), megabytes);
        }
        char pages[24] = "";
        if (info.pageCount) {
          snprintf(pages, sizeof(pages), tr(STR_BOOK_PAGES_FORMAT), static_cast<unsigned>(info.pageCount));
        }
        join(sizeText, pages);
        break;
      }
      case 2:
        snprintf(out, size, "%s", info.series);
        break;
      case 3:
        if (info.collections[0]) snprintf(out, size, "%s: %s", tr(STR_STORYTELLER_COLLECTIONS), info.collections);
        break;
      case 4: {
        char year[8] = "";
        if (info.year) snprintf(year, sizeof(year), "%u", static_cast<unsigned>(info.year));
        char language[sizeof(info.language)];
        for (size_t i = 0; i < sizeof(language); ++i) {
          language[i] = static_cast<char>(toupper(static_cast<unsigned char>(info.language[i])));
        }
        join(year, language);
        break;
      }
      default:
        if (info.tags[0]) snprintf(out, size, "%s: %s", tr(STR_STORYTELLER_TAGS), info.tags);
        break;
    }
    if (out[0] && found++ == index) return true;
  }
  out[0] = '\0';
  return false;
}

void OpdsBookBrowserActivity::pumpDescriptionCover() {
  if (!descriptionCoverWanted() || descriptionCoverFor == selectorIndex) return;
  const int target = selectorIndex;
  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  const std::string url = UrlUtils::resolveReference(feedUrl, entries[target].thumbnailHref);
  const std::string path = OpdsCoverCache::pathFor(url, DESCRIPTION_COVER_WIDTH, DESCRIPTION_COVER_HEIGHT);
  bool ok = Storage.exists(path.c_str());
  // A fetch holds the loop for a TLS round trip: wait until the buttons rest,
  // so stepping through books with Next stays quick.
  if (!ok && millis() - lastInputMs < DESCRIPTION_COVER_IDLE_MS) return;
  if (!ok) {
    if (ESP.getMaxAllocHeap() < DESCRIPTION_COVER_MIN_BLOCK) {
      // A cover needs its own TLS session and a JPEG decoder. On the C3 the
      // catalog's kept-alive connection can leave too little room for both,
      // so let it go; the next page or book reconnects.
      LOG_INF("OPDS", "Closing the catalog connection for a cover (largest block %u)",
              static_cast<unsigned>(ESP.getMaxAllocHeap()));
      catalogClient.reset();
    }
    bool busy = false;
    const auto result = [&] {
      OpdsDownloadQueue::NetworkGuard guard{OpdsDownloadQueue::NetworkGuard::NoWait{}};
      busy = guard.busy();
      return busy ? OpdsCoverCache::FetchResult::FAILED
                  : OpdsCoverCache::fetch(url, path, DESCRIPTION_COVER_WIDTH, DESCRIPTION_COVER_HEIGHT, server.username,
                                          server.password, UrlUtils::ensureProtocol(server.url), authHeaders.get());
    }();
    if (busy) return;  // a book is downloading over TLS: try once it is done
    ok = result == OpdsCoverCache::FetchResult::OK;
    if (result != OpdsCoverCache::FetchResult::NO_COVER) coverFailures = ok ? 0 : coverFailures + 1;
    if (result == OpdsCoverCache::FetchResult::UNSUPPORTED || coverFailures >= COVER_MAX_FAILURES) {
      LOG_INF("OPDS", "Covers off for this visit (%s)",
              result == OpdsCoverCache::FetchResult::UNSUPPORTED ? "not supported by the server" : "repeated failures");
      {
        RenderLock lock;
        coversOff = true;
        descriptionCoverPixels.reset();
        descriptionCoverFor = -1;
      }
      requestUpdate();
      return;
    }
  }
  if (ok && !descriptionCoverPixels) {
    // One cover at a time: 2.7 KB while a description page is open.
    descriptionCoverPixels = makeUniqueNoThrow<uint8_t[]>(DESCRIPTION_COVER_BYTES);
    if (!descriptionCoverPixels) {
      LOG_ERR("OPDS", "Cannot allocate the description cover (%u bytes)",
              static_cast<unsigned>(DESCRIPTION_COVER_BYTES));
      ok = false;
    }
  }
  uint16_t width = 0;
  uint16_t height = 0;
  // descriptionCoverFor is not target here, so render() does not read the
  // buffer while it is filled.
  ok = ok && OpdsCoverCache::loadBw1(path, descriptionCoverPixels.get(), DESCRIPTION_COVER_BYTES, width, height);
  {
    RenderLock lock;
    if (state != BrowserState::DESCRIPTION || selectorIndex != target) return;  // moved on meanwhile
    if (ok) {
      descriptionCoverRef = fui::BitmapRef{descriptionCoverPixels.get(), width, height, fui::BitmapFormat::BW1, false};
      descriptionCoverFor = static_cast<int16_t>(target);
      LOG_INF("OPDS", "Description cover %ux%u (free %u)", width, height, static_cast<unsigned>(ESP.getFreeHeap()));
    } else {
      descriptionCoverTried = static_cast<int16_t>(target);  // lay the page out without the cover box
    }
  }
  requestUpdate();
}

#if CROSSINK_OPDS_LIST_COVERS
void OpdsBookBrowserActivity::pumpCovers() {
  if (coverSize <= 0 || !entries) return;  // not laid out yet
  const int boxWidth = coverSize * 2 / 3;
  if (static_cast<size_t>((boxWidth + 7) / 8) * coverSize > COVER_BYTES) return;
  if (!coverPixels) {
    coverPixels = makeUniqueNoThrow<uint8_t[]>(COVER_SLOTS * COVER_BYTES);
    if (!coverPixels) {
      LOG_ERR("OPDS", "Cannot allocate cover slots (%u bytes)", static_cast<unsigned>(COVER_SLOTS * COVER_BYTES));
      listHasBooks = false;  // text-only list
      return;
    }
  }
  const int first = topIndex;
  const int last = std::min(static_cast<int>(entryCount), topIndex + visibleRows);
  int target = -1;
  {
    RenderLock lock;  // render() reads the slots through provideRow()
    // Release the slots of rows that scrolled out of view.
    std::replace_if(
        coverEntry.begin(), coverEntry.end(),
        [first, last](const int16_t entry) { return entry >= 0 && (entry < first || entry >= last); }, -1);
    for (int i = first; i < last && target < 0; ++i) {
      const auto& entry = entries[i];
      if (entry.type != OpdsEntryType::BOOK || entry.thumbnailHref.empty() || coverFailed.test(i)) continue;
      if (std::find(coverEntry.begin(), coverEntry.end(), static_cast<int16_t>(i)) == coverEntry.end()) target = i;
    }
  }
  if (target < 0) {
    // Page complete: one repaint for the covers that arrived since the last.
    if (coversDirty) {
      coversDirty = false;
      coversPaintedMs = millis();
      requestUpdate();
    }
    return;
  }
  const auto free = std::find(coverEntry.begin(), coverEntry.end(), static_cast<int16_t>(-1));
  if (free == coverEntry.end()) return;
  const size_t slot = static_cast<size_t>(free - coverEntry.begin());

  const std::string feedUrl = UrlUtils::buildUrl(server.url, currentPath);
  const std::string url = UrlUtils::resolveReference(feedUrl, entries[target].thumbnailHref);
  const std::string path = OpdsCoverCache::pathFor(url, boxWidth, coverSize);
  bool ok = Storage.exists(path.c_str());
  if (!ok && millis() - lastInputMs < COVER_FETCH_IDLE_MS) return;  // fetch once the buttons rest
  if (!ok) {
    auto result = OpdsCoverCache::FetchResult::FAILED;
    {
      OpdsDownloadQueue::NetworkGuard guard{OpdsDownloadQueue::NetworkGuard::NoWait{}};
      if (guard.busy()) return;  // the worker is mid-book over TLS: try this cover later
      result = OpdsCoverCache::fetch(url, path, boxWidth, coverSize, server.username, server.password,
                                     UrlUtils::ensureProtocol(server.url), authHeaders.get());
    }
    ok = result == OpdsCoverCache::FetchResult::OK;
    // A book without a cover is normal; only real failures count.
    if (result != OpdsCoverCache::FetchResult::NO_COVER) coverFailures = ok ? 0 : coverFailures + 1;
    if (result == OpdsCoverCache::FetchResult::UNSUPPORTED || coverFailures >= COVER_MAX_FAILURES) {
      // Every other cover would fail the same way: stop asking and draw the
      // list as text. Covers already on the card stay unused until next time.
      LOG_INF("OPDS", "Covers off for this visit (%s)",
              result == OpdsCoverCache::FetchResult::UNSUPPORTED ? "not supported by the server" : "repeated failures");
      {
        RenderLock lock;
        coversOff = true;
        coverEntry.fill(-1);
      }
      requestUpdate();
      return;
    }
  }
  uint16_t width = 0;
  uint16_t height = 0;
  // The slot is unreferenced (-1) until published below, so it can be filled
  // without the render lock.
  uint8_t* pixels = &coverPixels[slot * COVER_BYTES];
  ok = ok && OpdsCoverCache::loadBw1(path, pixels, COVER_BYTES, width, height);
  {
    RenderLock lock;
    if (target >= static_cast<int>(entryCount)) return;  // the list changed meanwhile
    if (!ok) {
      coverFailed.set(target);
      return;
    }
    coverRefs[slot] = fui::BitmapRef{pixels, width, height, fui::BitmapFormat::BW1, false};
    coverEntry[slot] = static_cast<int16_t>(target);
    coversDirty = true;
  }
  // A slow connection still shows progress now and then.
  if (millis() - coversPaintedMs > 2500) {
    coversDirty = false;
    coversPaintedMs = millis();
    requestUpdate();
  }
}
#endif  // CROSSINK_OPDS_LIST_COVERS
#endif  // CROSSINK_OPDS_COVERS

void OpdsBookBrowserActivity::offerToOpen(const std::string& path, const std::string& title) {
  auto dialog = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_OPEN_DOWNLOADED_BOOK), title);
  if (!dialog) {
    LOG_ERR("OPDS", "Cannot allocate open-book dialog");
    return;  // the book is saved; staying in the catalog is fine
  }
  dialog->setOptionLabels(StrId::STR_STAY_HERE, StrId::STR_OPEN);
  startActivityForResult(std::move(dialog), [this, path](const ActivityResult& result) {
    if (result.isCancelled) {
      requestUpdate();
      return;
    }
    openBook(path);
  });
}

void OpdsBookBrowserActivity::openBook(const std::string& path) {
  // A restart skips onExit: stop the background downloads first, or the
  // worker dies mid-write and can leave the queue unreadable (then deleted).
  if (OpdsDownloadQueue::instance().running()) OpdsDownloadQueue::instance().stop(20000);
#ifdef SIMULATOR
  activityManager.goToReader(path, true);
#else
  // Leave the network boot straight into the reader, as File Transfer does.
  APP_STATE.openEpubPath = path;
  if (!APP_STATE.saveToFile() || !silentRestartToReader()) {
    LOG_ERR("OPDS", "Cannot reopen into %s", path.c_str());
    onGoHome();
  }
#endif
}

bool OpdsBookBrowserActivity::findDownloadedPath(const OpdsEntry& book, std::string& path) const {
  if (bookPath(book, path) && Storage.exists(path.c_str())) return true;
  if (!storytellerLibrary) return false;
  if (legacyStorytellerPath(book, path) && !nameTakenByAnotherBook(book, path) && Storage.exists(path.c_str())) {
    return true;
  }
  // Saved under another name (an older name format, or "~<id>" for a second
  // book with the same title): the download map has the name it was saved as.
  std::string fileName;
  if (!mappedFileName(book, fileName)) return false;
  std::string folder;
  if (!OpdsDownloadFolder::normalize(OpdsDownloadFolder::effective(server.downloadFolder, SETTINGS.opdsDownloadFolder),
                                     folder)) {
    return false;
  }
  if (folder.empty() || folder == "/") folder = STORYTELLER_FOLDER;
  path = folder + '/' + storytellerShard(fileName) + '/' + fileName;
  if (Storage.exists(path.c_str())) return true;
  if (!legacyStorytellerPath(book, folder)) return false;
  path = FsHelpers::extractFolderPath(folder);
  if (path != "/") path += '/';
  path += fileName;
  return Storage.exists(path.c_str());
}

void OpdsBookBrowserActivity::confirmCancelQueued(const OpdsEntry& book) {
  const std::string url = UrlUtils::resolveReference(UrlUtils::buildUrl(server.url, currentPath), book.href);
  auto dialog = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_CANCEL_DOWNLOAD), book.title);
  if (!dialog) {
    LOG_ERR("OPDS", "Cannot allocate cancel-download dialog");
    return;
  }
  dialog->setOptionLabels(StrId::STR_KEEP_DOWNLOADING, StrId::STR_CANCEL_DOWNLOAD_ACTION);
  startActivityForResult(std::move(dialog), [this, url](const ActivityResult& result) {
    if (!result.isCancelled && !OpdsDownloadQueue::instance().cancel(url)) {
      LOG_INF("OPDS", "Nothing to cancel for %s", UrlUtils::forLog(url).c_str());
    }
    RenderLock lock;
    if (currentPath.empty()) {
      buildStorytellerMenu();
    } else {
      markDownloadedEntries();
    }
    requestUpdate();
  });
}

bool OpdsBookBrowserActivity::confirmLeaveWhileDownloading() {
  if (!storytellerLibrary || !OpdsDownloadQueue::instance().running()) return false;
  auto dialog = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_STOP_DOWNLOADS),
                                                        tr(STR_LEAVE_STOPS_DOWNLOADS));
  // Without the dialog, leave as before rather than trap the reader here.
  if (!dialog) {
    LOG_ERR("OPDS", "Cannot allocate leave-downloads dialog");
    return false;
  }
  dialog->setOptionLabels(StrId::STR_KEEP_DOWNLOADING, StrId::STR_STOP_AND_LEAVE);
  startActivityForResult(std::move(dialog), [this](const ActivityResult& result) {
    // onExit stops the worker; the next visit clears what is left.
    if (!result.isCancelled) {
      onGoHome();
      return;
    }
    requestUpdate();
  });
  return true;
}

void OpdsBookBrowserActivity::activateFromDescription() {
  if (!entries || selectorIndex < 0 || selectorIndex >= static_cast<int>(entryCount)) return;
  const auto& book = entries[selectorIndex];
  std::string path;
  if (downloaded.test(selectorIndex) && findDownloadedPath(book, path)) {
    openBook(path);
    return;
  }
  if (storytellerLibrary && queued.test(selectorIndex)) {
    {
      RenderLock lock;
      state = BrowserState::BROWSING;
      uiReady = false;
      descriptionLines.clear();
    }
    confirmCancelQueued(book);
    return;
  }
  requestDownload(book);
}

const char* OpdsBookBrowserActivity::descriptionActionLabel() const {
  if (entryCount > 0 && selectorIndex >= 0 && selectorIndex < static_cast<int>(entryCount)) {
    if (downloaded.test(selectorIndex)) return tr(STR_READ);
    if (storytellerLibrary && queued.test(selectorIndex)) return tr(STR_CANCEL);
  }
  return tr(STR_DOWNLOAD);
}

void OpdsBookBrowserActivity::confirmDeleteBook() {
  if (!entries || selectorIndex < 0 || selectorIndex >= static_cast<int>(entryCount)) return;
  if (OpdsDownloadQueue::instance().running()) {
    // The worker writes to the card; deleting waits until it stops, as Delete downloaded does.
    auto notice =
        makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_DELETE_DOWNLOADED_STOP_FIRST), "");
    if (!notice) return;
    notice->setSingleOption();
    startActivityForResult(std::move(notice), [this](const ActivityResult&) { requestUpdate(); });
    return;
  }
  const int index = selectorIndex;
  auto dialog =
      makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_DELETE_BOOK_CONFIRM), entries[index].title);
  if (!dialog) {
    LOG_ERR("OPDS", "Cannot allocate the delete-book dialog");
    return;
  }
  dialog->setOptionLabels(StrId::STR_CANCEL, StrId::STR_DELETE);
  startActivityForResult(std::move(dialog), [this, index](const ActivityResult& result) {
    if (result.isCancelled || !entries || index >= static_cast<int>(entryCount)) {
      requestUpdate();
      return;
    }
    const auto& book = entries[index];
    std::string forget;  // the download record names files by their base name
    std::string path;
    if (findDownloadedPath(book, path)) {
      if (!deleteDownloadedFile(path)) {
        requestUpdate();
        return;
      }
      forget = baseName(path);
    } else if (!mappedFileName(book, forget)) {
      LOG_ERR("OPDS", "Delete book: no file or record for %s", book.title.c_str());
    }
    if (!forget.empty()) {
      std::vector<std::string> names;
      if (reserveOneMore(names)) {
        names.push_back(std::move(forget));
        StorytellerSync::forgetDownloads(names);
      }
    }
    RenderLock lock;
    // The record changed: rebuild the index of downloaded books from scratch.
    std::vector<uint32_t>().swap(mappedBooks);
    std::vector<NameOwner>().swap(mappedNames);
    mapOffset = 0;
    mapIndexOk = true;
    library::invalidateLibraryIndex();
    refreshDownloadAllRow();
    requestUpdate();
  });
}

int OpdsBookBrowserActivity::adjacentBookIndex(const int direction) const {
  if (!entries || direction == 0 || selectorIndex < 0 || selectorIndex >= static_cast<int>(entryCount)) return -1;
  for (int i = selectorIndex + direction; i >= 0 && i < static_cast<int>(entryCount); i += direction) {
    if (entries[i].type == OpdsEntryType::BOOK) return i;
  }
  return -1;
}

void OpdsBookBrowserActivity::showAdjacentBook(const int direction) {
  const int next = adjacentBookIndex(direction);
  if (next < 0) return;
  {
    RenderLock lock;
    selectorIndex = next;
    // Back returns to the list with this book selected and on screen.
    topIndex = followListSelection(selectorIndex, topIndex, visibleRows, static_cast<int>(entryCount));
  }
  openPublication(entries[next]);
}
