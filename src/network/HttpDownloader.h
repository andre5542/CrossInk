#pragma once
#include <HalStorage.h>
#include <Stream.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "HttpRequestDiagnostics.h"

namespace freeink {
class SecureHttpClient;
}
class HttpCookieJar;

/**
 * HTTP client utility for fetching content and downloading files.
 * Streams requests through the configured HTTP transport so large downloads
 * do not need to fit in RAM.
 */
class HttpDownloader {
 public:
  using Header = std::pair<std::string, std::string>;
  using ProgressCallback = std::function<void(size_t downloaded, size_t total)>;
  using CancelCallback = std::function<bool()>;
  // Called with each body chunk as it arrives; return false to abort. Lets a
  // streaming parser consume the response without buffering the whole body.
  using DataCallback = std::function<bool(const uint8_t* data, size_t len)>;

  enum DownloadError {
    OK = 0,
    HTTP_ERROR,
    FILE_ERROR,
    ABORTED,
    INSUFFICIENT_SPACE,
    UNAUTHORIZED,
    FILE_EXISTS,  // Resolved destination needs explicit replacement approval.
  };

  // Why an HTTP_ERROR download failed, so the reader can say more than
  // "Download failed". Filled only by downloadToFile, only for HTTP_ERROR.
  enum class FailureCause : uint8_t {
    NONE,
    UNREACHABLE,      // No response at all (DNS, connect, TLS or a dead server).
    NOT_FOUND,        // 404 or 410: the server does not have the file.
    SERVER_ERROR,     // 5xx.
    HTTP_STATUS,      // Any other unexpected status.
    CONNECTION_LOST,  // The transfer started, then stopped and did not recover.
    DAMAGED,          // The whole file arrived but is empty or not what it should be.
  };
  struct FailureInfo {
    FailureCause cause = FailureCause::NONE;
    int status = 0;  // Last HTTP status seen, 0 when none.
    // How far the transfer got (bytes) and the file's size (0 when unknown),
    // so a failed SD write can say where it stopped. Filled for any failure.
    size_t received = 0;
    size_t total = 0;
    // SD writes that failed and were retried, and the card driver's error code
    // and data after the last one (0 when the transport reports none).
    uint8_t cardWriteFailures = 0;
    uint8_t cardErrorCode = 0;
    uint32_t cardErrorData = 0;
  };
  // The part of a failed download that is already on the card, kept so a
  // later call can carry on from it instead of starting the file over.
  struct ResumePoint {
    std::string validator;  // ETag or Last-Modified of the version the bytes belong to
    std::string path;       // staged file that holds them
    size_t bytes = 0;       // synced bytes kept; 0 means nothing is kept
  };

  enum class Transport {
    ESP_HTTP,
    WOLFSSL,
  };

  // Stack-scoped synchronous operation only, never an activity member. Opt-in
  // WOLFSSL reuse; no transport or authentication policy changes. At most eight
  // acquisitions or 30 seconds may share a client before the next request
  // replaces it. Destruction ends retention immediately; no idle/background task.
  class Session {
   public:
    Session();
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    void reset();
    // Downloader implementation hook; callers only pass this via options.
    freeink::SecureHttpClient* acquire(const std::string& url);

   private:
    struct State;
    std::unique_ptr<State> state_;
  };

  struct DownloadOptions {
    explicit DownloadOptions(bool preservePartial = false, bool resumePartial = false,
                             CancelCallback shouldCancel = nullptr, size_t bufferSize = 0,
                             Transport transport = Transport::ESP_HTTP)
        : preservePartial(preservePartial),
          resumePartial(resumePartial),
          shouldCancel(std::move(shouldCancel)),
          bufferSize(bufferSize),
          transport(transport) {}

    Session* session = nullptr;  // Borrowed; default preserves one-request lifetime.
    // Connect, header and idle-read timeout for one request; 0 keeps the
    // default (60 s). Catalog pages use less so a dead server fails sooner.
    uint32_t timeoutMs = 0;
    std::string* finalUrl = nullptr;  // Receives only a successful final response URL.
    uint8_t maxAttempts = 20;         // File reconnect budget, clamped to [1, 20].
    // Borrowed for the synchronous call; never forwarded to a different origin.
    const std::vector<Header>* headers = nullptr;
    // WOLFSSL only. Sent on every hop, including redirects to another host,
    // so it must not carry credentials (for example an OPDS Accept header).
    const char* accept = nullptr;
    // WOLFSSL only. Borrowed: receives Set-Cookie from every hop (redirects
    // included) and supplies matching cookies to each request.
    HttpCookieJar* cookies = nullptr;
    // Opt-in, bounded 401 body sink. Never feeds an error body to a file/parser.
    // A captured challenge is still UNAUTHORIZED; callers decide whether to retry.
    DataCallback authChallenge;
    bool preservePartial;
    bool resumePartial;
    CancelCallback shouldCancel;
    size_t bufferSize;
    // ESP_HTTP receive storage, separate from the streamed body chunk. Zero
    // preserves the 4 KiB default; official small-header asset requests use 1 KiB.
    uint16_t httpReceiveBufferSize = 0;
    Transport transport;
    // Borrowed only for this synchronous request. Basic credentials are sent
    // only to this origin; empty keeps the request URL as the credential origin.
    std::string_view authorizationOrigin;
    // Download into the private transfer directory and publish to destPath once the
    // transfer succeeds, so a failed or interrupted download never replaces
    // (or deletes) an existing file and never leaves a truncated one behind
    // under the real name.
    bool stageAsPart = false;
    // Opt-in asset contract: success also requires deleting the transaction backup.
    bool requireBackupCleanup = false;
    // Checks the finished file before it is accepted (and, with stageAsPart,
    // before it replaces destPath). Returning false fails the download and
    // removes the file. Catches bodies cut short without a Content-Length.
    bool (*validate)(const std::string& path) = nullptr;
    // Optional context-aware check, also run before publication. Both checks
    // must pass when both are supplied. Context is borrowed for this call.
    bool (*validateWithContext)(const std::string& path, void* context) = nullptr;
    void* validationContext = nullptr;
    // Hard limits include any resumed bytes. Zero leaves the corresponding
    // limit unspecified. Enforced on declared totals and before every body
    // write/callback, including chunked or close-delimited responses.
    size_t maxBytes = 0;
    size_t expectedBytes = 0;
    // Number of redirects after the initial request; zero prohibits redirects.
    uint8_t maxRedirects = 4;
    // Optional fixed endpoint policy. Checked before contacting the initial
    // URL and every redirect target, with an absolute URL. This is a routing
    // restriction, not TLS authentication (WOLFSSL currently uses insecure TLS).
    bool (*allowUrl)(std::string_view url, void* context) = nullptr;
    void* urlContext = nullptr;
    // Once the response length is known, fail with INSUFFICIENT_SPACE before
    // writing anything if the SD card cannot hold the file. The first check
    // can scan the whole FAT, so leave it off for small files.
    bool checkFreeSpace = false;
    // Opt in only for bulk WOLFSSL transfers. Reserve after request text is
    // freed; other transports and SDK builds without retention ignore this.
    bool reserveFullRecord = false;
    // OPDS EPUBs only: choose the final response's safe Content-Disposition
    // basename, falling back to destPath. Requires stageAsPart. A collision
    // returns FILE_EXISTS before touching the partial or complete book.
    bool useServerFilename = false;
    // Borrowed for this synchronous call; approval applies to exactly one path.
    std::string_view overwriteApprovedPath;
    // Receives the chosen path, including when FILE_EXISTS requests approval.
    std::string* resolvedPath = nullptr;
    // Borrowed. Read when the transfer ends: true keeps the synced partial of
    // an ABORTED download, so a later call with resumePartial continues it
    // (the background queue pauses a book this way for a page load).
    const bool* keepPartialOnAbort = nullptr;
    // Borrowed for this synchronous call: receives why an HTTP_ERROR failed.
    FailureInfo* failure = nullptr;
    // Borrowed, in and out; staged, fixed-name downloads only. In: when it
    // names this download's staged file and holds a validator, the transfer
    // carries on at its byte count with If-Range (a changed file starts over).
    // Out: once the transfer has run, bytes is 0 unless a failed transfer
    // (lost connection or SD write failure, not a cancel) kept its synced part
    // for another call; the caller then owns that file and removes it if it
    // never comes back. Left alone when the call fails before transferring.
    ResumePoint* resumePoint = nullptr;
  };

  // The SD step behind the last FILE_ERROR (for example "write" or "publish"),
  // or "" when the last file error left none. Shown in error messages so a
  // failure on the device can be told apart without a serial log.
  static const char* lastFileErrorStep();

  /**
   * Fetch text content from a URL with optional credentials.
   */
  static bool fetchUrl(const std::string& url, std::string& outContent, const std::string& username = "",
                       const std::string& password = "");

  static bool fetchUrl(const std::string& url, Stream& stream, const std::string& username = "",
                       const std::string& password = "");

  /**
   * Stream the response body to onData as it arrives, without buffering it.
   */
  static bool fetchUrl(const std::string& url, const DataCallback& onData, const std::string& username = "",
                       const std::string& password = "");

  /**
   * Stream a URL with cancellation/progress support and a detailed result.
   * Optional diagnostics are reset on entry and borrowed only during this call.
   */
  static DownloadError streamUrl(const std::string& url, const DataCallback& onData,
                                 ProgressCallback progress = nullptr, const std::string& username = "",
                                 const std::string& password = "", DownloadOptions options = DownloadOptions(),
                                 HttpRequestDiagnostics* diagnostics = nullptr);

  /**
   * Download a file to the SD card with optional credentials.
   */
  static DownloadError downloadToFile(const std::string& url, const std::string& destPath,
                                      ProgressCallback progress = nullptr, bool* cancelFlag = nullptr,
                                      const std::string& username = "", const std::string& password = "",
                                      DownloadOptions options = DownloadOptions());
};
