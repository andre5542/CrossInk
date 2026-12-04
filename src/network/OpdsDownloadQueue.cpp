#include "OpdsDownloadQueue.h"

#include <Arduino.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <StorytellerSync.h>
#include <ZipFile.h>

#include <cstdio>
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
// Heap stack, freed when the run ends. HTTP plus file publication measured
// well under this in the simulator; TLS handshakes need the headroom.
constexpr uint32_t TASK_STACK_BYTES = 10 * 1024;
constexpr size_t DOWNLOAD_BUFFER_SIZE = 2048;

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

bool isEpubArchive(const std::string& path) {
  ZipFile zip(path);
  size_t size = 0;
  return zip.getInflatedFileSize("META-INF/container.xml", &size) && size > 0;
}
}  // namespace

OpdsDownloadQueue& OpdsDownloadQueue::instance() {
  static OpdsDownloadQueue queue;
  return queue;
}

bool OpdsDownloadQueue::append(const std::string& url, const std::string& path, const std::string& title) {
  if (!appendLine(QUEUE_PATH, url, path, title)) return false;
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
  if (!Storage.exists(QUEUE_PATH) || !readPosition(offset, doneCount, failedCount)) return 0;
  HalFile file;
  if (!Storage.openFileForRead(TAG, QUEUE_PATH, file)) return 0;
  size_t lines = 0;
  if (file.seekSet(offset)) {
    char chunk[64];
    int read;
    bool pending = false;
    while ((read = file.read(chunk, sizeof(chunk))) > 0) {
      for (int i = 0; i < read; ++i) {
        if (chunk[i] == '\n') {
          ++lines;
          pending = false;
        } else {
          pending = true;
        }
      }
    }
    if (pending) ++lines;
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
  if (!Storage.exists(QUEUE_PATH) || !readPosition(offset, doneCount, failedCount)) return;
  const auto line = makeUniqueNoThrow<char[]>(LINE_CAP);
  if (!line) {
    LOG_ERR(TAG, "Cannot allocate %u bytes to read the queue", static_cast<unsigned>(LINE_CAP));
    return;
  }
  // One open file for the whole pass: readLine() reopens per line, which is
  // fine for the worker but slow for a full scan.
  HalFile file;
  if (!Storage.openFileForRead(TAG, QUEUE_PATH, file)) return;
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
    if (second) {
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
  remaining_.store(0);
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
  tls_ = UrlUtils::ensureProtocol(server.url).rfind("https://", 0) == 0;
  if (!netMutex_) netMutex_ = xSemaphoreCreateMutex();
  if (tls_ && !netMutex_) {
    LOG_ERR(TAG, "Cannot create the network lock");
    return false;
  }
  stopRequested_.store(false);
  authRejected_.store(false);
  running_.store(true);
  // The stack is heap-allocated only for the run, so readers pay nothing.
  if (xTaskCreate(&OpdsDownloadQueue::taskEntry, "DownloadQueue", TASK_STACK_BYTES, this, 1, &task_) != pdPASS) {
    LOG_ERR(TAG, "Cannot start the download task (free=%u)", static_cast<unsigned>(ESP.getFreeHeap()));
    running_.store(false);
    task_ = nullptr;
    return false;
  }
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

bool OpdsDownloadQueue::lockNetwork() {
  if (!tls_ || !running_.load() || !netMutex_) return false;
  xSemaphoreTake(netMutex_, portMAX_DELAY);
  return true;
}

bool OpdsDownloadQueue::tryLockNetwork(bool& busy) {
  busy = false;
  if (!tls_ || !running_.load() || !netMutex_) return false;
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
  remaining_.store(-1);  // the failed books, if any, become the queue
  Storage.remove(QUEUE_PATH);
  Storage.remove(POSITION_PATH);
  // Failed books become the queue again, offered as Resume.
  if (Storage.exists(FAILED_PATH) && !Storage.rename(FAILED_PATH, QUEUE_PATH)) {
    LOG_ERR(TAG, "Cannot keep the failed downloads for a retry");
  }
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
    if (!path || !title) {
      offset = next;  // malformed or overlong line
      if (remaining_.load() > 0) remaining_.fetch_sub(1);
      continue;
    }
    *path++ = '\0';
    *title++ = '\0';

    const std::string folder = FsHelpers::extractFolderPath(path);
    if (folder != "/" && !Storage.mkdir(folder.c_str()) && !Storage.exists(folder.c_str())) {
      LOG_ERR(TAG, "Cannot create %s", folder.c_str());
    }
    bytesDone_.store(0);
    bytesTotal_.store(0);
    HttpDownloader::DownloadOptions options;
    options.shouldCancel = [this] { return stopRequested_.load(); };
    options.bufferSize = DOWNLOAD_BUFFER_SIZE;
    options.reserveFullRecord = true;
    options.transport = HttpDownloader::Transport::WOLFSSL;
    options.authorizationOrigin = origin;
    options.headers = authHeaders_.get();
    options.stageAsPart = true;
    options.checkFreeSpace = true;
    options.validate = &isEpubArchive;
    std::string resolvedPath;
    options.resolvedPath = &resolvedPath;

    LOG_DBG(TAG, "Downloading %s -> %s", UrlUtils::forLog(url).c_str(), path);
    HttpDownloader::DownloadError result;
    {
      // The worker always locks for TLS: it is running by definition here.
      const bool locked = tls_ && netMutex_ && xSemaphoreTake(netMutex_, portMAX_DELAY) == pdTRUE;
      result = HttpDownloader::downloadToFile(
          url, path,
          [this](const size_t downloaded, const size_t total) {
            bytesDone_.store(static_cast<uint32_t>(downloaded));
            bytesTotal_.store(static_cast<uint32_t>(total));
          },
          nullptr, server_.username, server_.password, options);
      if (locked) xSemaphoreGive(netMutex_);
    }

    if (result == HttpDownloader::ABORTED) break;  // stays queued
    if (result == HttpDownloader::UNAUTHORIZED && !server_.bearerToken.empty()) {
      // The linked token expired (or was revoked): every other book would
      // fail the same way. Keep them all queued until the reader is linked again.
      LOG_ERR(TAG, "Storyteller rejected the linked token; downloads paused");
      authRejected_.store(true);
      break;
    }
    if (result == HttpDownloader::OK) {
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
      appendLine(FAILED_PATH, url, path, title);
      ++failedCount;
      if (result == HttpDownloader::INSUFFICIENT_SPACE) {
        stopRequested_.store(true);
      }
    }
    offset = next;
    if (remaining_.load() > 0) remaining_.fetch_sub(1);
    if (!writePosition(offset, doneCount, failedCount)) LOG_ERR(TAG, "Cannot save the queue position");
    done_.store(doneCount);
    failed_.store(failedCount);
    generation_.fetch_add(1);
  }
  if (reachedEnd) finishRun();
  LOG_INF(TAG, "Download run %s: %u done, %u failed", reachedEnd ? "finished" : "paused", doneCount, failedCount);
}
