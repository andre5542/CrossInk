#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include "OpdsServerStore.h"
#include "storyteller/OpdsAuthHeaders.h"

/**
 * A download queue on the SD card, worked through by a background task.
 *
 * The OPDS browser appends books (Download all walks every page of a feed),
 * then start() downloads them one at a time while the browser stays usable.
 * Progress is kept on the card after each book, so leaving the screen or a
 * reboot only interrupts the book in flight; the queue resumes next time.
 *
 * Queue: /.crosspoint/download_queue.tsv, one "url \t path \t title" line per
 * book. Position: download_queue.pos, "byteOffset done failed". Books that fail
 * go to download_queue_failed.tsv, which becomes the queue again when the run
 * ends, so Resume retries them.
 *
 * Concurrency: one worker, one download at a time, and FilePublication
 * recovery must not run while it works (it would treat the in-flight staged
 * file as interrupted). The worker holds networkLock() around each download
 * and catalog requests take it too, so only one transfer uses the network at
 * a time. wolfSSL is built SINGLE_THREADED, which requires this for https.
 * A catalog request does not wait for the whole book: between network buffers
 * the worker hands the lock over and pauses (its connection stays open) until
 * the page has loaded, as long as the heap has room for a second connection
 * (see CATALOG_YIELD_MIN_*). Without that room it closes its connection
 * instead, keeps the part of the book already on the card, and continues it
 * with a Range request once the page has loaded.
 *
 * Cancelling a book overwrites the first byte of its line with '#', which
 * every reader of the queue skips; the book in flight is aborted.
 */
// Appends one line to /.crosspoint/download_log.txt (kept under 24 KB): speed,
// signal and memory per book, and why a download failed, so a problem on the
// reader can be looked at afterwards without a serial cable.
void appendDownloadLog(const char* format, ...) __attribute__((format(printf, 1, 2)));

class OpdsDownloadQueue {
 public:
  // Heap stack of the worker, allocated for each run.
  static constexpr uint32_t TASK_STACK_BYTES = 10 * 1024;

  static OpdsDownloadQueue& instance();

  // --- Queue file (main task) ---
  bool append(const std::string& url, const std::string& path, const std::string& title);
  // Books not yet attempted (0 when there is no queue).
  size_t remaining();
  // Calls `visit` with the URL and path of every book still waiting, in one pass.
  void forEachQueued(void (*visit)(const char* url, size_t urlLength, const char* path, size_t pathLength,
                                   void* context),
                     void* context);
  // The same for every book that has failed so far in the current run.
  void forEachFailed(void (*visit)(const char* url, size_t urlLength, const char* path, size_t pathLength,
                                   void* context),
                     void* context);
  // The queue holds only the books that failed in the last run, kept for
  // Resume. False while a run is going: then they are waiting again.
  bool holdsFailedBooks() const { return !running_.load() && holdsFailed_.load(); }
  void discard();
  // Removes the book with this download URL from the queue, aborting it when
  // it is the book in flight. False when it is not waiting.
  bool cancel(const std::string& url);

  // --- Worker ---
  // Copies the server's URL and credentials for the run. False when already
  // running, the queue is empty, or the task could not be created.
  bool start(const OpdsServer& server);
  void requestStop() { stopRequested_.store(true); }
  // Requests a stop and waits for the book in flight to unwind (cancelled
  // between chunks). Returns false on timeout.
  bool stop(uint32_t timeoutMs);
  bool running() const { return running_.load(); }
  // The last run stopped because the server rejected the linked Storyteller
  // token (a link lasts 30 days). The book in flight stays queued.
  bool authRejected() const { return authRejected_.load(); }

  // Counters for the current run; read from any task.
  uint16_t done() const { return done_.load(); }
  uint16_t failed() const { return failed_.load(); }
  uint16_t total() const { return total_.load(); }
  // Bumped after every finished book so the UI can refresh its badges.
  uint32_t generation() const { return generation_.load(); }
  uint32_t bytesDone() const { return bytesDone_.load(); }
  uint32_t bytesTotal() const { return bytesTotal_.load(); }
  // Percent of the book in flight, or -1 before its size is known (still
  // connecting, or the server sent no length).
  int bookPercent() const {
    const uint32_t total = bytesTotal_.load();
    if (total == 0) return -1;
    const uint64_t done = bytesDone_.load();
    return static_cast<int>(done >= total ? 100 : done * 100 / total);
  }
  // Key of the book in flight (keyFor() of its queued URL), 0 when idle.
  uint32_t currentBook() const { return currentBook_.load(); }
  // Title of the book in flight ("" when idle), copied into `out`.
  void currentTitle(char* out, size_t capacity);
  // Average speed of the book in flight since it (re)connected, in bytes per
  // second; 0 until a second of data has arrived.
  uint32_t bytesPerSecond() const;
  static uint32_t keyFor(const char* url, size_t length);
  static uint32_t keyFor(const char* url) { return keyFor(url, std::strlen(url)); }

  // Serializes network use between the worker and catalog requests. A no-op
  // while the worker is idle; releases only what it took.
  class NetworkGuard {
   public:
    NetworkGuard() : taken_(instance().lockNetwork(nullptr, nullptr, cancelled_)) {}
    // Waits like the default guard, but asks `cancel` every 100 ms while the
    // worker holds the network: a page load the reader backs out of stops
    // waiting (cancelled() is then true and nothing was taken).
    using CancelPoll = bool (*)(void* context);
    NetworkGuard(CancelPoll cancel, void* context) : taken_(instance().lockNetwork(cancel, context, cancelled_)) {}
    bool cancelled() const { return cancelled_; }
    // Does not wait: busy() is true when the worker holds the network, so
    // optional work (covers) can try again later instead of stalling the UI
    // for a whole book download.
    struct NoWait {};
    explicit NetworkGuard(NoWait) : taken_(instance().tryLockNetwork(busy_)) {}
    bool busy() const { return busy_; }
    ~NetworkGuard() {
      if (taken_) instance().unlockNetwork();
    }
    NetworkGuard(const NetworkGuard&) = delete;
    NetworkGuard& operator=(const NetworkGuard&) = delete;

   private:
    bool busy_ = false;
    bool cancelled_ = false;  // before taken_: lockNetwork() sets it while taken_ is initialized
    bool taken_;
  };

 private:
  OpdsDownloadQueue() = default;

  bool lockNetwork(NetworkGuard::CancelPoll cancel, void* context, bool& cancelled);
  bool tryLockNetwork(bool& busy);
  void unlockNetwork();
  static void taskEntry(void* context);
  void run();
  bool readPosition(size_t& offset, uint16_t& doneCount, uint16_t& failedCount);
  // One pass over the lines of `path` from `offset`; the caller holds FileLock.
  void forEachLine(const char* path, size_t offset,
                   void (*visit)(const char* url, size_t urlLength, const char* path, size_t pathLength, void* context),
                   void* context);
  bool writePosition(size_t offset, uint16_t doneCount, uint16_t failedCount);
  // Reads the line at `offset`; false at the end of the queue.
  bool readLine(size_t& offset, char* line, size_t capacity, size_t& length);
  void finishRun();

  OpdsServer server_;
  OpdsAuthHeaders authHeaders_;
  SemaphoreHandle_t netMutex_ = nullptr;
  TaskHandle_t task_ = nullptr;
  std::atomic<bool> running_{false};
  std::atomic<bool> stopRequested_{false};
  std::atomic<bool> authRejected_{false};
  std::atomic<bool> holdsFailed_{false};
  // The worker is blocked on netMutex_: optional work (covers) must not take
  // the network ahead of it, or on one core it never gets a turn.
  std::atomic<bool> workerWaiting_{false};
  // Catalog requests blocked on netMutex_. The worker hands the network over
  // between buffers of a book (pausing its own connection) while this is set.
  std::atomic<uint8_t> catalogWaiting_{0};
  // Called by the worker between buffers while it holds netMutex_.
  // False when the page needs the book to close its connection first.
  bool yieldToCatalog();
  // FNV-1a of the URL in flight (0 when idle), and of a book to abort.
  std::atomic<uint32_t> currentBook_{0};
  std::atomic<uint32_t> skipBook_{0};
  // Serializes queue-file access between the worker and the browser: on the
  // card only one handle should have a file open at a time.
  SemaphoreHandle_t fileMutex_ = nullptr;
  class FileLock;
  std::atomic<uint16_t> done_{0};
  std::atomic<uint16_t> failed_{0};
  std::atomic<uint16_t> total_{0};
  std::atomic<uint32_t> generation_{0};
  std::atomic<uint32_t> bytesDone_{0};
  std::atomic<uint32_t> bytesTotal_{0};
  // Speed: bytes and time of the first progress report of this connection.
  std::atomic<uint32_t> rateStartBytes_{0};
  std::atomic<uint32_t> rateStartMs_{0};
  // Guarded by fileMutex_ (FileLock).
  char currentTitle_[96] = {};
  // Books since the last free-space check (a FAT scan that can take seconds).
  uint8_t booksSinceSpaceCheck_ = 0;
  // Books not yet attempted, or -1 until counted: counting reads the whole
  // queue, which the menu and badges would otherwise do on every refresh.
  std::atomic<int32_t> remaining_{-1};
};
