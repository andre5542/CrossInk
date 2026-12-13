#include "storyteller/OpdsDownloadQueue.h"

#include <Arduino.h>
#include <FilePublication.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <StorytellerSync.h>
#include <WiFi.h>
#include <ZipFile.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "network/HttpDownloader.h"
#include "util/BookCacheUtils.h"
#include "util/UrlUtils.h"

namespace {
constexpr const char* TAG = "DLQ";
constexpr const char* QUEUE_PATH = "/.crosspoint/download_queue.tsv";
constexpr const char* POSITION_PATH = "/.crosspoint/download_queue.pos";
constexpr const char* FAILED_PATH = "/.crosspoint/download_queue_failed.tsv";
// URL (~120) + path (FAT names are <= 255 bytes) + title (parser-bounded 160).
constexpr size_t LINE_CAP = 640;
// The worker stack (OpdsDownloadQueue::TASK_STACK_BYTES) is freed when the run
// ends. HTTP plus file publication measured well under it in the simulator;
// TLS handshakes need the headroom.
constexpr uint32_t TASK_STACK_BYTES = OpdsDownloadQueue::TASK_STACK_BYTES;
constexpr size_t DOWNLOAD_BUFFER_SIZE = 2048;
// Heap a page load needs beside a paused book: a second socket, the feed
// parser's buffers and, for an https catalog, a TLS session whose 16 KB
// record buffer must be one block.
constexpr uint32_t CATALOG_YIELD_MIN_FREE = 56 * 1024;
constexpr uint32_t CATALOG_YIELD_MIN_BLOCK = 24 * 1024;
// Free space is checked before the first book of a run and then every few
// books: on a large FAT32 card the check reads the whole FAT (seconds over SPI).
constexpr uint8_t SPACE_CHECK_EVERY_BOOKS = 8;
// A connection that crawls (under SLOW_MIN_BYTES in SLOW_WINDOW_MS) is closed
// and the book resumed on a fresh one from where it stopped: a TCP connection
// that lost packets can stay in long retransmission back-offs and trickle at
// well under 1 KB/s while a new one runs at full speed.
constexpr uint32_t SLOW_WINDOW_MS = 20000;
constexpr uint32_t SLOW_MIN_BYTES = 8 * 1024;
constexpr uint8_t SLOW_MAX_RESTARTS = 3;
// One line per book (speed, Wi-Fi signal, memory) and per reconnect, so a slow
// download on the reader can be looked at afterwards without a serial cable.
constexpr const char* DIAG_PATH = "/.crosspoint/download_log.txt";
constexpr size_t DIAG_MAX_BYTES = 24 * 1024;

int wifiRssi() { return WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0; }

bool appendLine(const char* path, const std::string& a, const std::string& b, const std::string& c) {
  if (!Storage.ensureDirectoryExists("/.crosspoint")) return false;
  HalFile file = Storage.open(path, O_WRONLY | O_CREAT | O_APPEND);
  if (!file) {
    LOG_ERR(TAG, "Cannot open %s", path);
    return false;
  }
  // Tabs and newlines would break the line format; OPDS fields never need them.
  auto put = [&file](const std::string& field) {
    for (const char ch : field) {
      const char out = ch == '\t' || ch == '\n' || ch == '\r' ? ' ' : ch;
      if (file.write(&out, 1) != 1) return false;
    }
    return true;
  };
  const bool ok =
      put(a) && file.write("\t", 1) == 1 && put(b) && file.write("\t", 1) == 1 && put(c) && file.write("\n", 1) == 1;
  const bool closed = file.close();
  if (!ok || !closed) LOG_ERR(TAG, "Cannot append to %s", path);
  return ok && closed;
}

uint32_t urlKey(const char* url) { return OpdsDownloadQueue::keyFor(url); }

BaseType_t createWorker(void (*entry)(void*), void* context, TaskHandle_t* handle) {
#ifdef SIMULATOR
  // Test hook: the first N starts fail as when the heap has no free block
  // big enough for the task stack (seen as "Queued" forever on the C3).
  static int simFailures =
      std::getenv("CROSSINK_SIM_DLQ_START_FAILURES") ? std::atoi(std::getenv("CROSSINK_SIM_DLQ_START_FAILURES")) : 0;
  if (simFailures > 0) {
    --simFailures;
    return pdFALSE;  // pdFAIL on ESP-IDF
  }
#endif
  return xTaskCreate(entry, "DownloadQueue", TASK_STACK_BYTES, context, 1, handle);
}

bool isEpubArchive(const std::string& path) {
  ZipFile zip(path);
  size_t size = 0;
  return zip.getInflatedFileSize("META-INF/container.xml", &size) && size > 0;
}
}  // namespace

void appendDownloadLog(const char* format, ...) {
  char line[224];
  va_list args;
  va_start(args, format);
  const int n = vsnprintf(line, sizeof(line) - 1, format, args);
  va_end(args);
  if (n <= 0) return;
  size_t length = std::min(static_cast<size_t>(n), sizeof(line) - 2);
  line[length++] = '\n';
  if (!Storage.ensureDirectoryExists("/.crosspoint")) return;
  {
    FsFile existing;
    if (Storage.exists(DIAG_PATH) && Storage.openFileForRead(TAG, DIAG_PATH, existing)) {
      const size_t size = existing.size();
      existing.close();
      if (size > DIAG_MAX_BYTES) Storage.remove(DIAG_PATH);  // keep the newest, bounded
    }
  }
  HalFile file = Storage.open(DIAG_PATH, O_WRONLY | O_CREAT | O_APPEND);
  if (!file) return;
  file.write(line, length);
  file.close();
}

class OpdsDownloadQueue::FileLock {
 public:
  explicit FileLock(const OpdsDownloadQueue& queue) : mutex_(queue.fileMutex_) {
    if (mutex_) xSemaphoreTake(mutex_, portMAX_DELAY);
  }
  ~FileLock() {
    if (mutex_) xSemaphoreGive(mutex_);
  }
  FileLock(const FileLock&) = delete;
  FileLock& operator=(const FileLock&) = delete;

 private:
  SemaphoreHandle_t mutex_;
};

uint32_t OpdsDownloadQueue::keyFor(const char* url, const size_t length) {
  uint32_t hash = 2166136261u;  // FNV-1a
  for (const char* end = url + length; url < end; ++url) hash = (hash ^ static_cast<uint8_t>(*url)) * 16777619u;
  return hash ? hash : 1;  // 0 means "nothing in flight"
}

OpdsDownloadQueue& OpdsDownloadQueue::instance() {
  static OpdsDownloadQueue queue;
  // First called from the main task, before any worker exists.
  if (!queue.fileMutex_) queue.fileMutex_ = xSemaphoreCreateMutex();
  return queue;
}

bool OpdsDownloadQueue::append(const std::string& link, const std::string& path, const std::string& title) {
  std::string url = link;
  if (!StorytellerSync::keepEbookOnly(url)) {
    LOG_INF(TAG, "Not queued (no plain ebook): %s", title.c_str());
    return false;
  }
  {
    FileLock lock(*this);
    if (!appendLine(QUEUE_PATH, url, path, title)) return false;
  }
  int32_t known = remaining_.load();
  while (known >= 0 && !remaining_.compare_exchange_weak(known, known + 1)) {
  }
  // The worker reads the total once per run; count additions made meanwhile.
  if (running_.load()) total_.fetch_add(1);
  return true;
}

bool OpdsDownloadQueue::readPosition(size_t& offset, uint16_t& doneCount, uint16_t& failedCount) {
  offset = 0;
  doneCount = failedCount = 0;
  char text[48] = {};
  if (!Storage.exists(POSITION_PATH)) return true;
  if (Storage.readFileToBuffer(POSITION_PATH, text, sizeof(text)) == 0) return false;
  unsigned long o = 0, d = 0, f = 0;
  if (std::sscanf(text, "%lu %lu %lu", &o, &d, &f) != 3) return false;
  offset = o;
  doneCount = static_cast<uint16_t>(d);
  failedCount = static_cast<uint16_t>(f);
  return true;
}

bool OpdsDownloadQueue::writePosition(const size_t offset, const uint16_t doneCount, const uint16_t failedCount) {
  char text[48];
  snprintf(text, sizeof(text), "%lu %u %u\n", static_cast<unsigned long>(offset), doneCount, failedCount);
  HalFile file;
  if (!Storage.openFileForWrite(TAG, POSITION_PATH, file)) return false;
  const size_t length = std::strlen(text);
  const bool ok = file.write(text, length) == length;
  return file.close() && ok;
}

bool OpdsDownloadQueue::readLine(size_t& offset, char* line, const size_t capacity, size_t& length) {
  length = 0;
  FileLock lock(*this);
  HalFile file;
  if (!Storage.exists(QUEUE_PATH) || !Storage.openFileForRead(TAG, QUEUE_PATH, file)) return false;
  if (!file.seekSet(offset)) {
    file.close();
    return false;
  }
  bool any = false;
  bool overflow = false;
  char chunk[64];
  int read;
  while ((read = file.read(chunk, sizeof(chunk))) > 0) {
    for (int i = 0; i < read; ++i) {
      any = true;
      ++offset;
      if (chunk[i] == '\n') {
        file.close();
        line[overflow ? 0 : length] = '\0';
        if (overflow) length = 0;  // skipped: longer than any valid entry
        return true;
      }
      if (length + 1 < capacity) {
        line[length++] = chunk[i];
      } else {
        overflow = true;
      }
    }
  }
  file.close();
  line[overflow ? 0 : length] = '\0';
  if (overflow) length = 0;
  return any;  // a last line without a newline still counts
}

size_t OpdsDownloadQueue::remaining() {
  const int32_t known = remaining_.load();
  if (known >= 0) return static_cast<size_t>(known);
  size_t offset;
  uint16_t doneCount, failedCount;
  FileLock lock(*this);
  if (!Storage.exists(QUEUE_PATH) || !readPosition(offset, doneCount, failedCount)) return 0;
  HalFile file;
  if (!Storage.openFileForRead(TAG, QUEUE_PATH, file)) return 0;
  size_t lines = 0;
  if (file.seekSet(offset)) {
    char chunk[64];
    int read;
    bool lineStart = true;  // a cancelled book's line starts with '#'
    while ((read = file.read(chunk, sizeof(chunk))) > 0) {
      for (int i = 0; i < read; ++i) {
        if (chunk[i] == '\n') {
          lineStart = true;
          continue;
        }
        if (lineStart && chunk[i] != '#') ++lines;
        lineStart = false;
      }
    }
  }
  file.close();
  remaining_.store(static_cast<int32_t>(lines));
  return lines;
}

void OpdsDownloadQueue::forEachQueued(void (*visit)(const char* url, size_t urlLength, const char* path,
                                                    size_t pathLength, void* context),
                                      void* context) {
  size_t offset;
  uint16_t doneCount, failedCount;
  FileLock lock(*this);
  if (!Storage.exists(QUEUE_PATH) || !readPosition(offset, doneCount, failedCount)) return;
  forEachLine(QUEUE_PATH, offset, visit, context);
}

void OpdsDownloadQueue::forEachFailed(void (*visit)(const char* url, size_t urlLength, const char* path,
                                                    size_t pathLength, void* context),
                                      void* context) {
  FileLock lock(*this);
  if (!Storage.exists(FAILED_PATH)) return;
  forEachLine(FAILED_PATH, 0, visit, context);
}

void OpdsDownloadQueue::forEachLine(const char* path, const size_t offset,
                                    void (*visit)(const char* url, size_t urlLength, const char* path,
                                                  size_t pathLength, void* context),
                                    void* context) {
  const auto line = makeUniqueNoThrow<char[]>(LINE_CAP);
  if (!line) {
    LOG_ERR(TAG, "Cannot allocate %u bytes to read the queue", static_cast<unsigned>(LINE_CAP));
    return;
  }
  // One open file for the whole pass: readLine() reopens per line, which is
  // fine for the worker but slow for a full scan.
  HalFile file;
  if (!Storage.openFileForRead(TAG, path, file)) return;
  if (!file.seekSet(offset)) {
    file.close();
    return;
  }
  size_t length = 0;
  char chunk[64];
  int read;
  auto emit = [&]() {
    line[length] = '\0';
    const char* first = std::strchr(line.get(), '\t');
    const char* second = first ? std::strchr(first + 1, '\t') : nullptr;
    if (second && line[0] != '#') {
      visit(line.get(), static_cast<size_t>(first - line.get()), first + 1, static_cast<size_t>(second - first - 1),
            context);
    }
    length = 0;
  };
  while ((read = file.read(chunk, sizeof(chunk))) > 0) {
    for (int i = 0; i < read; ++i) {
      if (chunk[i] == '\n') {
        emit();
      } else if (length + 1 < LINE_CAP) {
        line[length++] = chunk[i];
      }
    }
  }
  if (length > 0) emit();
  file.close();
}

void OpdsDownloadQueue::discard() {
  if (running_.load()) return;
  FileLock lock(*this);
  remaining_.store(0);
  holdsFailed_.store(false);
  Storage.remove(QUEUE_PATH);
  Storage.remove(POSITION_PATH);
  Storage.remove(FAILED_PATH);
}

bool OpdsDownloadQueue::start(const OpdsServer& server) {
  if (running_.load()) return false;
  if (remaining() == 0) {
    // Nothing left: tidy a finished queue so Resume is not offered again.
    finishRun();
    return false;
  }
  server_ = server;
  authHeaders_.set(server_);
  if (!netMutex_) netMutex_ = xSemaphoreCreateMutex();
  if (!netMutex_) {
    LOG_ERR(TAG, "Cannot create the network lock");
    return false;
  }
  stopRequested_.store(false);
  skipBook_.store(0);
  authRejected_.store(false);
  // A retry run makes the failed books ordinary waiting ones again.
  const bool heldFailed = holdsFailed_.exchange(false);
  running_.store(true);
  bytesDone_.store(0);
  bytesTotal_.store(0);
  booksSinceSpaceCheck_ = 0;
  // The stack is heap-allocated only for the run, so readers pay nothing.
  if (createWorker(&OpdsDownloadQueue::taskEntry, this, &task_) != pdPASS) {
    LOG_ERR(TAG, "Cannot start the download task (free=%u, largest block=%u, need %u)",
            static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()),
            static_cast<unsigned>(TASK_STACK_BYTES));
    running_.store(false);
    task_ = nullptr;
    holdsFailed_.store(heldFailed);
    return false;
  }
  LOG_INF(TAG, "Download task started (free=%u, largest block=%u)", static_cast<unsigned>(ESP.getFreeHeap()),
          static_cast<unsigned>(ESP.getMaxAllocHeap()));
  return true;
}

bool OpdsDownloadQueue::stop(const uint32_t timeoutMs) {
  stopRequested_.store(true);
  const uint32_t started = millis();
  while (running_.load()) {
    if (millis() - started >= timeoutMs) {
      LOG_ERR(TAG, "Download task did not stop within %lu ms", static_cast<unsigned long>(timeoutMs));
      return false;
    }
    delay(10);
  }
  return true;
}

bool OpdsDownloadQueue::cancel(const std::string& url) {
  if (url.empty()) return false;
  if (running_.load() && currentBook_.load() == urlKey(url.c_str())) {
    // In flight: the worker aborts between chunks and drops it. Keyed by book,
    // so a request that arrives just after it finished skips nothing else.
    skipBook_.store(urlKey(url.c_str()));
    return true;
  }
  size_t offset;
  uint16_t doneCount, failedCount;
  FileLock lock(*this);
  if (!Storage.exists(QUEUE_PATH) || !readPosition(offset, doneCount, failedCount)) return false;
  HalFile file = Storage.open(QUEUE_PATH, O_RDWR);
  if (!file) {
    LOG_ERR(TAG, "Cannot open %s", QUEUE_PATH);
    return false;
  }
  // Find a waiting line that starts with "<url>\t"; compare as it streams.
  bool found = false;
  size_t lineStart = offset;
  if (file.seekSet(offset)) {
    size_t matched = 0;  // bytes of "<url>\t" matched on this line, or SIZE_MAX
    constexpr size_t MISMATCH = static_cast<size_t>(-1);
    size_t position = offset;
    char chunk[64];
    int read;
    while (!found && (read = file.read(chunk, sizeof(chunk))) > 0) {
      for (int i = 0; i < read; ++i, ++position) {
        const char c = chunk[i];
        if (c == '\n') {
          lineStart = position + 1;
          matched = 0;
          continue;
        }
        if (matched == MISMATCH) continue;
        if (matched < url.size() ? c == url[matched] : c == '\t') {
          if (++matched == url.size() + 1) {
            found = true;
            break;
          }
        } else {
          matched = MISMATCH;
        }
      }
    }
  }
  bool ok = false;
  if (found) ok = file.seekSet(lineStart) && file.write("#", 1) == 1;
  const bool closed = file.close();
  if (!found) return false;
  if (!ok || !closed) {
    LOG_ERR(TAG, "Cannot cancel a queued download");
    return false;
  }
  int32_t known = remaining_.load();
  while (known > 0 && !remaining_.compare_exchange_weak(known, known - 1)) {
  }
  if (running_.load() && total_.load() > 0) total_.fetch_sub(1);
  generation_.fetch_add(1);
  return true;
}

bool OpdsDownloadQueue::lockNetwork(const NetworkGuard::CancelPoll cancel, void* context, bool& cancelled) {
  cancelled = false;
  if (!running_.load() || !netMutex_) return false;
  // Ask the worker to pause between buffers instead of making the page wait
  // for the rest of the book (minutes for a large one on the C3's Wi-Fi).
  catalogWaiting_.fetch_add(1);
  const unsigned long waitStart = millis();
  // The worker can only let go between reads; while it connects or waits on
  // a slow server that can take a while, so keep asking whether the reader
  // gave up on this page instead of blocking without end.
  while (xSemaphoreTake(netMutex_, cancel ? 100 / portTICK_PERIOD_MS : portMAX_DELAY) != pdTRUE) {
    if (cancel && cancel(context)) {
      catalogWaiting_.fetch_sub(1);
      cancelled = true;
      LOG_INF(TAG, "Page load gave up waiting for the download after %lu ms", millis() - waitStart);
      return false;
    }
  }
  catalogWaiting_.fetch_sub(1);
  const unsigned long waited = millis() - waitStart;
  if (waited >= 100) LOG_DBG(TAG, "Page load waited %lu ms for the download", waited);
  return true;
}

bool OpdsDownloadQueue::yieldToCatalog() {
  if (catalogWaiting_.load() == 0) return true;
  // The paused book keeps its socket and buffers, so the page needs room for
  // a second connection (a TLS handshake for an https catalog). Without it,
  // the book must close its connection first (see run()): never make the page
  // wait for the rest of the book, which can take minutes and leaves the
  // screen on "Loading" with no button answering.
  const uint32_t freeHeap = ESP.getFreeHeap();
  const uint32_t largest = ESP.getMaxAllocHeap();
#ifdef SIMULATOR
  // Test hook: behave as on a C3 whose heap has no room for a second connection.
  static const bool simNoRoom = std::getenv("CROSSINK_SIM_DLQ_NO_YIELD_ROOM") != nullptr;
  if (simNoRoom || freeHeap < CATALOG_YIELD_MIN_FREE || largest < CATALOG_YIELD_MIN_BLOCK) {
#else
  if (freeHeap < CATALOG_YIELD_MIN_FREE || largest < CATALOG_YIELD_MIN_BLOCK) {
#endif
    LOG_INF(TAG, "Pausing the book for a page load (free=%u, largest block=%u)", static_cast<unsigned>(freeHeap),
            static_cast<unsigned>(largest));
    return false;
  }
  xSemaphoreGive(netMutex_);
  // Giving a mutex wakes the waiter but doesn't switch to it at equal
  // priority: pause so it takes the network before this task asks again.
  vTaskDelay(20 / portTICK_PERIOD_MS);
  xSemaphoreTake(netMutex_, portMAX_DELAY);
  return true;
}

void OpdsDownloadQueue::currentTitle(char* out, const size_t capacity) {
  if (!out || capacity == 0) return;
  FileLock lock(*this);
  snprintf(out, capacity, "%s", currentTitle_);
}

uint32_t OpdsDownloadQueue::bytesPerSecond() const {
  const uint32_t startMs = rateStartMs_.load();
  if (startMs == 0) return 0;
  const uint32_t elapsed = millis() - startMs;
  if (elapsed < 1000) return 0;
  const uint32_t done = bytesDone_.load();
  const uint32_t start = rateStartBytes_.load();
  return done > start ? static_cast<uint32_t>(static_cast<uint64_t>(done - start) * 1000 / elapsed) : 0;
}

bool OpdsDownloadQueue::tryLockNetwork(bool& busy) {
  busy = false;
  if (!running_.load() || !netMutex_) return false;
  // Let a waiting worker go first: a cover fetched as soon as the worker
  // released the network would take it back before the worker runs.
  if (workerWaiting_.load()) {
    busy = true;
    return false;
  }
  if (xSemaphoreTake(netMutex_, 0) == pdTRUE) return true;
  busy = true;
  return false;
}

void OpdsDownloadQueue::unlockNetwork() { xSemaphoreGive(netMutex_); }

void OpdsDownloadQueue::taskEntry(void* context) {
  auto* self = static_cast<OpdsDownloadQueue*>(context);
  self->run();
  self->task_ = nullptr;
  self->running_.store(false);
  vTaskDelete(nullptr);
}

void OpdsDownloadQueue::finishRun() {
  FileLock lock(*this);
  remaining_.store(-1);  // the failed books, if any, become the queue
  Storage.remove(QUEUE_PATH);
  Storage.remove(POSITION_PATH);
  // Failed books become the queue again, offered as Resume.
  bool kept = false;
  if (Storage.exists(FAILED_PATH)) {
    kept = Storage.rename(FAILED_PATH, QUEUE_PATH);
    if (!kept) LOG_ERR(TAG, "Cannot keep the failed downloads for a retry");
  }
  holdsFailed_.store(kept);
}

void OpdsDownloadQueue::run() {
  const auto line = makeUniqueNoThrow<char[]>(LINE_CAP);
  if (!line) {
    LOG_ERR(TAG, "Cannot allocate %u bytes for the queue", static_cast<unsigned>(LINE_CAP));
    return;
  }
  size_t offset;
  uint16_t doneCount, failedCount;
  if (!readPosition(offset, doneCount, failedCount)) {
    LOG_ERR(TAG, "Unreadable queue position; starting over");
    offset = doneCount = failedCount = 0;
  }
  done_.store(doneCount);
  failed_.store(failedCount);
  total_.store(static_cast<uint16_t>(doneCount + failedCount + remaining()));
  LOG_INF(TAG, "Downloading %u books (%u done before)", static_cast<unsigned>(total_.load() - doneCount - failedCount),
          static_cast<unsigned>(doneCount + failedCount));

  const std::string origin = UrlUtils::ensureProtocol(server_.url);
  bool reachedEnd = false;
  // A book paused for a page load continues from its partial file.
  uint32_t resumeBook = 0;
  std::string pausedPath;
  uint32_t slowBook = 0;  // the book the restarts below were counted for
  uint8_t slowRestarts = 0;
  while (!stopRequested_.load()) {
    size_t next = offset;
    size_t length = 0;
    if (!readLine(next, line.get(), LINE_CAP, length)) {
      reachedEnd = true;
      break;
    }
    char* url = line.get();
    char* path = std::strchr(url, '\t');
    char* title = path ? std::strchr(path + 1, '\t') : nullptr;
    std::string ebookUrl;
    if (path) ebookUrl.assign(url, static_cast<size_t>(path - url));
    if (!path || !title || url[0] == '#' || !StorytellerSync::keepEbookOnly(ebookUrl)) {
      offset = next;  // cancelled, malformed or overlong line
      if (remaining_.load() > 0) remaining_.fetch_sub(1);
      continue;
    }
    *path++ = '\0';
    *title++ = '\0';

    const std::string folder = FsHelpers::extractFolderPath(path);
    if (folder != "/" && !Storage.mkdir(folder.c_str()) && !Storage.exists(folder.c_str())) {
      LOG_ERR(TAG, "Cannot create %s", folder.c_str());
    }
    const uint32_t book = urlKey(url);
    const bool resuming = resumeBook == book;
    resumeBook = 0;
    if (!resuming) {
      bytesDone_.store(0);
      bytesTotal_.store(0);
    }
    rateStartMs_.store(0);
    {
      FileLock lock(*this);
      snprintf(currentTitle_, sizeof(currentTitle_), "%s", title);
    }
    currentBook_.store(book);
    HttpDownloader::DownloadOptions options;
    uint8_t polls = 0;
    bool holdsNetwork = false;
    bool paused = false;
    bool crawling = false;
    if (slowBook != book) {
      slowBook = book;
      slowRestarts = 0;
    }
    const bool mayRestart = slowRestarts < SLOW_MAX_RESTARTS;
    uint32_t windowStartMs = millis();
    uint32_t windowStartBytes = bytesDone_.load();
    options.shouldCancel = [this, book, mayRestart, &polls, &holdsNetwork, &paused, &crawling, &windowStartMs,
                            &windowStartBytes] {
      // Polled between network buffers. Every few buffers, give the main and
      // render tasks a tick: on the single-core C3 a busy download at equal
      // priority otherwise leaves the screen slow to answer buttons.
      if (++polls % 4 == 0) vTaskDelay(1);
      if (holdsNetwork && !paused && !yieldToCatalog()) paused = true;
      const uint32_t now = millis();
      if (now - windowStartMs >= SLOW_WINDOW_MS) {
        const uint32_t got = bytesDone_.load() - windowStartBytes;
        // Only once data has started: connecting has its own timeout.
        if (mayRestart && !paused && bytesTotal_.load() > 0 && got < SLOW_MIN_BYTES) {
          crawling = true;
          paused = true;  // keeps the partial file, like a pause for a page load
        }
        windowStartMs = now;
        windowStartBytes = bytesDone_.load();
      }
      return paused || stopRequested_.load() || skipBook_.load() == book;
    };
    // Keep what is on the card only for a pause; a stop or cancel drops it.
    options.keepPartialOnAbort = &paused;
    options.resumePartial = resuming;
    options.bufferSize = DOWNLOAD_BUFFER_SIZE;
    options.reserveFullRecord = true;
    options.transport = HttpDownloader::Transport::WOLFSSL;
    options.authorizationOrigin = origin;
    options.headers = authHeaders_.get();
    options.stageAsPart = true;
    options.checkFreeSpace = booksSinceSpaceCheck_ == 0;
    options.validate = &isEpubArchive;
    std::string resolvedPath;
    options.resolvedPath = &resolvedPath;
    HttpDownloader::FailureInfo failure;
    options.failure = &failure;

    LOG_DBG(TAG, "Downloading %s -> %s", UrlUtils::forLog(url).c_str(), path);
    HttpDownloader::DownloadError result;
    const unsigned long bookStartMs = millis();
    {
      // One transfer at a time (see the class comment); running by definition here.
      workerWaiting_.store(true);
      const bool locked = netMutex_ && xSemaphoreTake(netMutex_, portMAX_DELAY) == pdTRUE;
      workerWaiting_.store(false);
      holdsNetwork = locked;
      result = HttpDownloader::downloadToFile(
          url, path,
          [this](const size_t downloaded, const size_t total) {
            bytesDone_.store(static_cast<uint32_t>(downloaded));
            bytesTotal_.store(static_cast<uint32_t>(total));
            if (rateStartMs_.load() == 0) {
              rateStartBytes_.store(static_cast<uint32_t>(downloaded));
              rateStartMs_.store(millis() | 1);  // 0 means "not started"
            }
          },
          nullptr, server_.username, server_.password, options);
      if (locked) xSemaphoreGive(netMutex_);
    }
    const unsigned long bookMs = millis() - bookStartMs;
    // Hand the network to a catalog request waiting for it (the browser's
    // page fetch). Giving a FreeRTOS mutex wakes the waiter but doesn't
    // switch to it at equal priority, so without a pause this task takes the
    // mutex back for the next book, and the waiting screen (with Power) stays
    // stuck until the whole queue is done.
    vTaskDelay(20 / portTICK_PERIOD_MS);

    if (result == HttpDownloader::ABORTED && paused && !stopRequested_.load() && skipBook_.load() != book) {
      if (crawling) {
        ++slowRestarts;
        LOG_ERR(TAG, "%s crawls (%u of %u bytes, rssi %d, free %u); reconnecting (%u/%u)", title,
                static_cast<unsigned>(bytesDone_.load()), static_cast<unsigned>(bytesTotal_.load()), wifiRssi(),
                static_cast<unsigned>(ESP.getFreeHeap()), slowRestarts, SLOW_MAX_RESTARTS);
        appendDownloadLog("slow %s: %u/%u B after %lu s, rssi %d, free %u, reconnect %u", title,
                          static_cast<unsigned>(bytesDone_.load()), static_cast<unsigned>(bytesTotal_.load()),
                          bookMs / 1000, wifiRssi(), static_cast<unsigned>(ESP.getFreeHeap()), slowRestarts);
      }
      // Paused for a page load (or a crawling connection): let the page have
      // the network, then continue this book from its partial file on a new
      // connection (the queue position does not move).
      const unsigned long waitStart = millis();
      while (catalogWaiting_.load() > 0 && !stopRequested_.load() && millis() - waitStart < 60000) {
        vTaskDelay(20 / portTICK_PERIOD_MS);
      }
      LOG_INF(TAG, "Continuing %s after a page load (%u bytes kept)", title, static_cast<unsigned>(bytesDone_.load()));
      resumeBook = book;
      pausedPath = path;
      continue;
    }
    currentBook_.store(0);
    {
      FileLock lock(*this);
      currentTitle_[0] = '\0';
    }
    rateStartMs_.store(0);
    booksSinceSpaceCheck_ =
        result == HttpDownloader::OK ? static_cast<uint8_t>((booksSinceSpaceCheck_ + 1) % SPACE_CHECK_EVERY_BOOKS) : 0;
    uint32_t wanted = book;
    const bool skipped = skipBook_.compare_exchange_strong(wanted, 0);
    if (result == HttpDownloader::ABORTED && !(skipped && !stopRequested_.load())) break;  // stays queued
    if (result == HttpDownloader::UNAUTHORIZED && !server_.bearerToken.empty()) {
      // The linked token expired (or was revoked): every other book would
      // fail the same way. Keep them all queued until the reader is linked again.
      LOG_ERR(TAG, "Storyteller rejected the linked token; downloads paused");
      authRejected_.store(true);
      break;
    }
    if (result == HttpDownloader::ABORTED) {
      // Cancelled by the reader: drop it from the queue, neither done nor failed.
      LOG_INF(TAG, "Download cancelled: %s", title);
      if (total_.load() > 0) total_.fetch_sub(1);
    } else if (result == HttpDownloader::OK) {
      // Speed of the last connection (after a pause, only the rest of the book).
      const uint32_t bytes = bytesTotal_.load() ? bytesTotal_.load() : bytesDone_.load();
      const uint32_t fetched = bytes > rateStartBytes_.load() ? bytes - rateStartBytes_.load() : bytes;
      LOG_INF(TAG, "Saved %s: %u KB, %u KB in %lu s (%lu KB/s)", title, static_cast<unsigned>(bytes / 1024),
              static_cast<unsigned>(fetched / 1024), bookMs / 1000,
              bookMs ? static_cast<unsigned long>(static_cast<uint64_t>(fetched) * 1000 / bookMs / 1024) : 0UL);
      appendDownloadLog(
          "saved %s: %u KB in %lu s (%lu KB/s), rssi %d, free %u, reconnects %u, card fails %u", title,
          static_cast<unsigned>(bytes / 1024), bookMs / 1000,
          bookMs ? static_cast<unsigned long>(static_cast<uint64_t>(fetched) * 1000 / bookMs / 1024) : 0UL, wifiRssi(),
          static_cast<unsigned>(ESP.getFreeHeap()), slowBook == book ? slowRestarts : 0,
          static_cast<unsigned>(failure.cardWriteFailures));
      StorytellerSync::rememberDownload(url, resolvedPath);
      if (!clearBookCachePreservingUserState(resolvedPath, true)) {
        LOG_ERR(TAG, "Saved %s, but its cache could not be refreshed", resolvedPath.c_str());
      }
      ++doneCount;
    } else if (result == HttpDownloader::FILE_EXISTS) {
      // Already on the card but not in the sync map (copied over, or from
      // before the map existed): keep it, and map it so it counts as downloaded.
      StorytellerSync::rememberDownload(url, path);
      ++doneCount;
    } else {
      LOG_ERR(TAG, "Download failed (%d): %s", static_cast<int>(result), title);
      const char* step = result == HttpDownloader::FILE_ERROR ? HttpDownloader::lastFileErrorStep() : "";
      appendDownloadLog(
          "failed %s: error %d%s%s at %u of %u B after %lu s, card fails %u (err 0x%02X/0x%02X), rssi %d, free %u",
          title, static_cast<int>(result), *step ? " sd " : "", step, static_cast<unsigned>(failure.received),
          static_cast<unsigned>(failure.total), bookMs / 1000, static_cast<unsigned>(failure.cardWriteFailures),
          static_cast<unsigned>(failure.cardErrorCode), static_cast<unsigned>(failure.cardErrorData & 0xFF), wifiRssi(),
          static_cast<unsigned>(ESP.getFreeHeap()));
      {
        FileLock lock(*this);  // the browser reads this list to mark failed rows
        appendLine(FAILED_PATH, url, path, title);
      }
      ++failedCount;
      if (result == HttpDownloader::INSUFFICIENT_SPACE) {
        stopRequested_.store(true);
      }
    }
    offset = next;
    if (remaining_.load() > 0) remaining_.fetch_sub(1);
    bool saved;
    {
      FileLock lock(*this);
      saved = writePosition(offset, doneCount, failedCount);
    }
    if (!saved) LOG_ERR(TAG, "Cannot save the queue position");
    done_.store(doneCount);
    failed_.store(failedCount);
    generation_.fetch_add(1);
  }
  if (resumeBook != 0) {
    // Stopped while a book was paused for a page load: drop its partial file.
    std::string staged;
    if (FilePublication::stagePath(pausedPath, "http-download", staged) && Storage.exists(staged.c_str()) &&
        !Storage.remove(staged.c_str())) {
      LOG_ERR(TAG, "Could not remove the paused partial %s", staged.c_str());
    }
  }
  if (reachedEnd) finishRun();
  LOG_INF(TAG, "Download run %s: %u done, %u failed", reachedEnd ? "finished" : "paused", doneCount, failedCount);
}
