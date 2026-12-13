#include "HttpDownloader.h"

#include <Arduino.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>
#include <base64.h>
#if defined(FREEINK_NET_WOLFSSL) || defined(FREEINK_NET_EXTERNAL_TLS)
#include <SecureHttpClient.h>
#endif
#include <FilePublication.h>
#include <TransferWriteCheckpoint.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <strings.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <utility>

#include "AppVersion.h"
#include "network/HttpCookieJar.h"
#include "network/HttpDownloadFilename.h"
#include "network/HttpDownloadResume.h"
#include "network/HttpRedirectPolicy.h"
#include "network/HttpSessionFraming.h"
#include "network/WifiPowerSaveGuard.h"
#include "util/UrlUtils.h"

struct HttpDownloader::Session::State {
#if defined(FREEINK_NET_WOLFSSL) || defined(FREEINK_NET_EXTERNAL_TLS)
  freeink::SecureHttpClient client;
#endif
  HttpRedirectPolicy::Url origin;
  uint32_t started = 0;
  unsigned requests = 0;
};
HttpDownloader::Session::Session() = default;
HttpDownloader::Session::~Session() = default;
void HttpDownloader::Session::reset() { state_.reset(); }
freeink::SecureHttpClient* HttpDownloader::Session::acquire(const std::string& url) {
#if defined(FREEINK_NET_WOLFSSL) || defined(FREEINK_NET_EXTERNAL_TLS)
  // Arduino-ESP32's heap APIs use MALLOC_CAP_INTERNAL, not PSRAM. Require
  // headroom for subsequent parsing and a contiguous TLS-sized working block;
  // low-memory callers still use the existing one-shot transport unchanged.
  constexpr unsigned MIN_FREE = 64 * 1024;
  constexpr unsigned MIN_BLOCK = 32 * 1024;
  if (ESP.getFreeHeap() < MIN_FREE || ESP.getMaxAllocHeap() < MIN_BLOCK) {
    LOG_DBG("HTTP", "Scoped reuse disabled: internal heap free=%u max=%u", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    reset();
    return nullptr;
  }
  HttpRedirectPolicy::Url origin;
  if (!HttpRedirectPolicy::parseUrl(url, origin) || !origin.https) {
    reset();
    return nullptr;
  }
  if (state_ && (state_->requests >= 8 || uint32_t(millis() - state_->started) >= 30000 ||
                 state_->origin.host != origin.host || state_->origin.port != origin.port))
    reset();
  if (!state_) {
    // One fallible SDK-client workspace per explicitly scoped operation, not
    // permanent RAM or a second transfer buffer. SDK owns/gates TLS buffers.
    state_ = makeUniqueNoThrow<State>();
    if (!state_) {
      LOG_ERR("HTTP", "Cannot allocate scoped HTTP session");
      return nullptr;
    }
    state_->origin = std::move(origin);
    state_->started = millis();
  }
  ++state_->requests;
  return &state_->client;
#else
  (void)url;
  return nullptr;
#endif
}

namespace {
// The SD step behind the last FILE_ERROR; see HttpDownloader::lastFileErrorStep().
const char* fileErrorStep = "";
struct SessionGuard {
  HttpDownloader::Session* session;
  std::string* finalUrl = nullptr;
  bool success = false;
  ~SessionGuard() {
    if (!success) {
      if (session) session->reset();
      if (finalUrl) finalUrl->clear();
    }
  }
};
constexpr size_t PROGRESS_UPDATE_BYTES = 64 * 1024;
constexpr uint32_t PROGRESS_UPDATE_MS = 250;
constexpr int HTTP_RX_BUF = 4096;
constexpr int HTTP_TX_BUF = 1024;
constexpr int HTTP_TIMEOUT_MS = 60000;
constexpr int HTTP_READ_POLL_TIMEOUT_MS = 5000;
constexpr uint32_t DOWNLOAD_IDLE_TIMEOUT_MS = 30000;
constexpr size_t DEFAULT_DOWNLOAD_BUFFER_SIZE = 2048;

void logNetworkState(const char* phase) {
  LOG_DBG("HTTP", "%s: heap free=%u maxAlloc=%u wifi=%d rssi=%d", phase, ESP.getFreeHeap(), ESP.getMaxAllocHeap(),
          static_cast<int>(WiFi.status()), WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0);
}

void logDownloadState(const char* phase, const size_t downloaded, const size_t total, const uint32_t idleMs) {
  LOG_ERR("HTTP", "%s after %zu/%zu bytes (idle=%lu ms, timeout=%lu ms)", phase, downloaded, total,
          static_cast<unsigned long>(idleMs), static_cast<unsigned long>(DOWNLOAD_IDLE_TIMEOUT_MS));
  logNetworkState(phase);
}

bool isRedirect(const int status) {
  return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

bool isBasicChallenge(std::string_view value) {
  if (value.size() > 8192) return false;
  bool quoted = false, escaped = false, boundary = true;
  for (size_t i = 0; i < value.size(); ++i) {
    const char c = value[i];
    if (quoted) {
      if (escaped)
        escaped = false;
      else if (c == '\\')
        escaped = true;
      else if (c == '"')
        quoted = false;
      continue;
    }
    if (c == '"') {
      quoted = true;
      boundary = false;
      continue;
    }
    if (c == ',') {
      boundary = true;
      continue;
    }
    if (!boundary || c == ' ' || c == '\t') continue;
    boundary = false;
    size_t end = i;
    while (end < value.size() && value[end] != ' ' && value[end] != '\t' && value[end] != ',' && value[end] != '=')
      ++end;
    size_t next = end;
    while (next < value.size() && (value[next] == ' ' || value[next] == '\t')) ++next;
    if (HttpRedirectPolicy::equalsIgnoreCase(value.substr(i, end - i), "Basic") &&
        (next == value.size() || value[next] != '='))
      return true;
  }
  return false;
}

struct ResponseHeaders {
  bool basicChallenge = false;
  std::string location;
  std::string range;
  std::string validator;
  std::string disposition;
  bool sawDisposition = false;
  bool captureDisposition = false;
};

esp_err_t captureLocationHeader(esp_http_client_event_t* evt) {
  auto* headers = static_cast<ResponseHeaders*>(evt->user_data);
  if (evt->event_id == HTTP_EVENT_ON_HEADER && headers && evt->header_key && evt->header_value) {
    if (strcasecmp(evt->header_key, "WWW-Authenticate") == 0)
      headers->basicChallenge |= isBasicChallenge(evt->header_value);
    if (strcasecmp(evt->header_key, "Location") == 0) headers->location.assign(evt->header_value);
    if (strcasecmp(evt->header_key, "ETag") == 0 && strncmp(evt->header_value, "W/", 2) != 0 &&
        strlen(evt->header_value) <= 128)
      headers->validator.assign(evt->header_value);
    if (strcasecmp(evt->header_key, "Last-Modified") == 0 && headers->validator.empty() &&
        strlen(evt->header_value) <= 128)
      headers->validator.assign(evt->header_value);
    if (headers->captureDisposition && strcasecmp(evt->header_key, "Content-Disposition") == 0) {
      // Bound extra header storage to 1 KB; duplicate headers are ambiguous.
      const size_t length = strnlen(evt->header_value, HttpDownloadFilename::MAX_HEADER_BYTES + 1);
      if (!headers->sawDisposition && length <= HttpDownloadFilename::MAX_HEADER_BYTES)
        headers->disposition.assign(evt->header_value, length);
      else
        headers->disposition.clear();
      headers->sawDisposition = true;
    }
    // Range headers are tiny; malformed oversized values must not grow RAM.
    if (strcasecmp(evt->header_key, "Content-Range") == 0)
      headers->range.assign(evt->header_value, strnlen(evt->header_value, 96));
  }
  return ESP_OK;
}

bool isCancelRequested(bool* cancelFlag, const HttpDownloader::CancelCallback& shouldCancel) {
  if (cancelFlag && *cancelFlag) return true;
  if (shouldCancel && shouldCancel()) {
    if (cancelFlag) *cancelFlag = true;
    return true;
  }
  return false;
}

class ProgressNotifier {
 public:
  explicit ProgressNotifier(const HttpDownloader::ProgressCallback& progress) : progress_(&progress) {}

  void setTotal(const size_t total) { total_ = total; }

  void notify(size_t downloaded, bool force) {
    // Known gap: with no Content-Length (chunked or close-delimited bodies)
    // total_ stays 0 and callers never hear about progress, so the OPDS
    // download screen sits at 0% until the transfer ends. Cancel still works
    // through shouldCancel. If a server ever does this for books, report
    // bytes on a timer with total 0 and draw an indeterminate bar.
    if (!progress_ || !*progress_ || total_ == 0) return;

    const uint32_t now = millis();
    if (force || downloaded == total_ || downloaded - lastProgressBytes_ >= PROGRESS_UPDATE_BYTES ||
        now - lastProgressMs_ >= PROGRESS_UPDATE_MS) {
      lastProgressBytes_ = downloaded;
      lastProgressMs_ = now;
      (*progress_)(downloaded, total_);
    }
  }

 private:
  size_t total_ = 0;
  size_t lastProgressBytes_ = 0;
  uint32_t lastProgressMs_ = 0;
  const HttpDownloader::ProgressCallback* progress_ = nullptr;
};

struct Sink {
  const std::vector<HttpDownloader::Header>* headers = nullptr;
  std::function<bool(const uint8_t*, size_t)> write;
  HttpDownloader::ProgressCallback progress;
  bool* cancelFlag = nullptr;
  HttpDownloader::CancelCallback shouldCancel;
  size_t resumeOffset = 0;
  size_t downloaded = 0;
  size_t total = 0;
  bool rangeIgnored = false;
  bool retryable = false;
  bool invalidResponse = false;
  // For FailureInfo: the last status seen, and whether any attempt got as far
  // as a body (so a later failure is a lost connection, not an unreachable server).
  int status = 0;
  bool responded = false;
  size_t responseEnd = 0;
  std::string validator;
  std::function<bool(std::string_view)> prepareDestination;
  HttpDownloader::DownloadError destinationError = HttpDownloader::OK;
  const HttpDownloader::DownloadOptions* options = nullptr;
  HttpRequestDiagnostics* diagnostics = nullptr;
};

bool acceptsBody(const Sink& sink, size_t count) {
  return HttpDownloadResume::accepts(sink.downloaded, sink.responseEnd, count) &&
         HttpDownloadResume::accepts(sink.downloaded, sink.options->maxBytes, count) &&
         HttpDownloadResume::accepts(sink.downloaded, sink.options->expectedBytes, count);
}

bool acceptsUrl(const Sink& sink, std::string_view url) {
  if (sink.options->allowUrl && !sink.options->allowUrl(url, sink.options->urlContext)) {
    LOG_ERR("HTTP", "URL rejected by download policy");
    return false;
  }
  return true;
}

bool hasExpectedSize(const Sink& sink) {
  if (sink.options->expectedBytes && sink.downloaded != sink.options->expectedBytes) {
    LOG_ERR("HTTP", "Size mismatch: got %zu, expected %zu", sink.downloaded, sink.options->expectedBytes);
    return false;
  }
  return true;
}

// Called before any response bytes reach the output, including empty bodies.
bool prepareResponse(Sink& sink, int status, std::string_view range, bool hasLength, size_t length,
                     const std::string& validator, std::string_view disposition) {
  if (status != 200 && status != 206) return false;
  if (status == 200 && sink.resumeOffset > 0) {
    sink.rangeIgnored = true;
    return false;
  }
  if (status == 206) {
    if ((!sink.validator.empty() && !validator.empty() && sink.validator != validator) ||
        !HttpDownloadResume::range(range, sink.resumeOffset, sink.total, hasLength, length, sink.total,
                                   sink.responseEnd)) {
      LOG_ERR("HTTP", "Invalid resumed response");
      sink.invalidResponse = true;
      return false;
    }
  } else if (status == 200) {
    sink.total = hasLength ? length : 0;
    sink.responseEnd = sink.total;
    sink.validator = validator;
  } else {
    return false;
  }
  if ((sink.options->maxBytes && sink.total > sink.options->maxBytes) ||
      (sink.options->expectedBytes && (hasLength || status == 206) && sink.total != sink.options->expectedBytes) ||
      !acceptsBody(sink, 0)) {
    LOG_ERR("HTTP", "Response exceeds download size policy");
    sink.invalidResponse = true;
    return false;
  }
  if (sink.prepareDestination && !sink.prepareDestination(disposition)) return false;
  sink.responded = true;
  return true;
}

void setRequestHeaders(esp_http_client_handle_t client, const std::string& username, const std::string& password,
                       size_t resumeOffset, bool sendAuthorization) {
  esp_http_client_set_header(client, "User-Agent", AppVersion::userAgent());
  esp_http_client_set_header(client, "Connection", "close");
  if (resumeOffset > 0) {
    char rangeHeader[40];
    snprintf(rangeHeader, sizeof(rangeHeader), "bytes=%zu-", resumeOffset);
    esp_http_client_set_header(client, "Range", rangeHeader);
    LOG_DBG("HTTP", "Resuming download at byte %zu", resumeOffset);
  }
  if (sendAuthorization) {
    const std::string credentials = username + ":" + password;
    const String header = "Basic " + base64::encode(credentials.c_str());
    esp_http_client_set_header(client, "Authorization", header.c_str());
  }
}

void logTlsError(esp_http_client_handle_t client, const char* phase) {
  int tlsError = 0;
  int tlsFlags = 0;
  const esp_err_t err = esp_http_client_get_and_clear_last_tls_error(client, &tlsError, &tlsFlags);
  if (err != ESP_OK || tlsError != 0 || tlsFlags != 0) {
    const int tlsCode = tlsError < 0 ? -tlsError : tlsError;
    LOG_ERR("HTTP", "%s TLS error: err=%s mbedtls=0x%x flags=0x%x", phase, esp_err_to_name(err), tlsCode, tlsFlags);
  }
}

#if defined(FREEINK_NET_WOLFSSL) || defined(FREEINK_NET_EXTERNAL_TLS)
std::string_view responseDisposition(const freeink::SecureHttpClient& http, const Sink& sink) {
  if (!sink.prepareDestination) return {};
  const auto* header = http.getUniqueHeader("content-disposition");
  return header ? std::string_view(*header) : std::string_view{};
}

std::string responseValidator(const freeink::SecureHttpClient& http) {
  std::string value = http.getHeader("etag");
  if (value.empty() || value.compare(0, 2, "W/") == 0 || value.size() > 128) value = http.getHeader("last-modified");
  if (value.size() > 128) value.clear();
  return value;
}
#endif

#if defined(FREEINK_NET_WOLFSSL) || defined(FREEINK_NET_EXTERNAL_TLS)
void storeCookies(const freeink::SecureHttpClient& http, const HttpRedirectPolicy::Url& origin, HttpCookieJar& jar) {
  if (const auto* single = http.getUniqueHeader("set-cookie")) {
    jar.store(origin, *single);
    return;
  }
  // Absent or repeated. Only a repeated Set-Cookie pays for the header copy.
  if (http.getHeader("set-cookie").empty()) return;
  for (const auto& header : http.getHeaders())
    if (header.first == "set-cookie") jar.store(origin, header.second);
}

HttpDownloader::DownloadError runGetWolfSsl(const std::string& url, const std::string& username,
                                            const std::string& password,
                                            const HttpRedirectPolicy::Url& credentialOrigin, const bool hasCredentials,
                                            Sink& sink, const size_t bufferSize) {
  SessionGuard sessionGuard{sink.options->session};
  (void)bufferSize;  // SecureHttpClient owns one fixed 1024-byte streaming buffer.
  std::string currentUrl = url;
  ProgressNotifier progressNotifier(sink.progress);

  for (uint16_t hop = 0; hop <= sink.options->maxRedirects; ++hop) {
    if (isCancelRequested(sink.cancelFlag, sink.shouldCancel)) return HttpDownloader::ABORTED;
    if (!acceptsUrl(sink, currentUrl)) return HttpDownloader::HTTP_ERROR;
    if (sink.diagnostics) *sink.diagnostics = {};
    HttpRedirectPolicy::Url currentOrigin;
    const bool currentParsed = HttpRedirectPolicy::parseUrl(currentUrl, currentOrigin);
    const bool sendAuthorization =
        currentParsed && HttpRedirectPolicy::shouldSendAuthorization(currentOrigin, credentialOrigin, hasCredentials);

    freeink::SecureHttpClient localHttp;
    auto* retained = sink.options->session ? sink.options->session->acquire(currentUrl) : nullptr;
    auto& http = retained ? *retained : localHttp;
    http.setReuse(retained != nullptr);
    http.setTimeout(sink.options->timeoutMs ? sink.options->timeoutMs : HTTP_TIMEOUT_MS);
    http.setReserveFullRecord(sink.options->reserveFullRecord);
    // SecureNet does not yet expose ESP-IDF's CA bundle. This matches the
    // existing KOSync transport; cross-origin hops omit Basic credentials.
    http.setInsecure();
    if (!http.begin(currentUrl)) {
      LOG_ERR("HTTP", "wolfSSL rejected URL: %s", UrlUtils::forLog(currentUrl).c_str());
      return HttpDownloader::HTTP_ERROR;
    }
    // Replace SecureHttpClient's built-in User-Agent so strict servers receive
    // exactly one header while retaining CrossInk's device/version identity.
    http.setUserAgent(AppVersion::userAgent());
    if (sink.headers && currentParsed &&
        HttpRedirectPolicy::shouldSendAuthorization(currentOrigin, credentialOrigin, true)) {
      for (const auto& h : *sink.headers) http.addHeader(h.first, h.second);
    }
    if (sink.options->accept) {
      http.addHeader("Accept", sink.options->accept);
      // Ask for the body as stored: the transport does not decompress.
      http.addHeader("Accept-Encoding", "identity");
    }
    if (sink.options->cookies && currentParsed) {
      std::string cookieHeader;
      if (sink.options->cookies->headerFor(currentOrigin, cookieHeader)) http.addHeader("Cookie", cookieHeader);
    }
    if (sink.resumeOffset > 0) {
      char rangeHeader[40];
      snprintf(rangeHeader, sizeof(rangeHeader), "bytes=%zu-", sink.resumeOffset);
      http.addHeader("Range", rangeHeader);
      if (!sink.validator.empty()) http.addHeader("If-Range", sink.validator);
      LOG_DBG("HTTP", "Resuming download at byte %zu", sink.resumeOffset);
    }
    if (sendAuthorization) {
      const std::string credentials = username + ":" + password;
      const String encoded = base64::encode(credentials.c_str());
      http.addHeader("Authorization", std::string("Basic ") + encoded.c_str());
    }

    LOG_DBG("HTTP", "wolfSSL GET: %s", UrlUtils::forLog(currentUrl).c_str());
    bool prepared = false;
    size_t challengeBytes = 0;
    bool challengeRejected = false;
    if (sink.diagnostics) {
      sink.diagnostics->attempted = true;
      sink.diagnostics->authorizationOriginMatched =
          currentParsed && HttpRedirectPolicy::sameOrigin(currentOrigin, credentialOrigin);
      sink.diagnostics->authorizationWithheld = hasCredentials && !sendAuthorization;
    }
    const int status = http.GET(
        [&http, &sink, &progressNotifier, &prepared, &challengeBytes, &challengeRejected](const uint8_t* data,
                                                                                          const size_t len) {
          const int responseStatus = http.getStatus();
          if (responseStatus == 401 && sink.options->authChallenge) {
            if (len > 8192 - challengeBytes || !sink.options->authChallenge(data, len)) {
              challengeRejected = true;
              return false;
            }
            challengeBytes += len;
            return true;
          }
          if (responseStatus != 200 && responseStatus != 206) return true;
          if (!prepared) {
            if (!prepareResponse(sink, responseStatus, http.getHeader("content-range"), http.hasContentLength(),
                                 http.getContentLength(), responseValidator(http), responseDisposition(http, sink)))
              return false;
            prepared = true;
            progressNotifier.setTotal(sink.total);
          }
          if (!acceptsBody(sink, len)) {
            LOG_ERR("HTTP", "Response exceeds download size policy");
            sink.invalidResponse = true;
            return false;
          }
          if (!sink.write(data, len)) {
            if (sink.diagnostics) sink.diagnostics->callbackRejected = true;
            return false;
          }
          sink.downloaded += len;
          progressNotifier.notify(sink.downloaded, false);
          return true;
        },
        [&sink]() { return isCancelRequested(sink.cancelFlag, sink.shouldCancel); });

    if (http.getStatus() > 0) sink.status = http.getStatus();
    // GET can fail after receiving headers (including a truncated 200).
    if (sink.diagnostics) {
      sink.diagnostics->status = http.getStatus();
      if (http.getStatus() == 401) {
        const auto* unique = http.getUniqueHeader("www-authenticate");
        if (unique)
          sink.diagnostics->basicChallenge = isBasicChallenge(*unique);
        else if (ESP.getFreeHeap() >= 24 * 1024 && ESP.getMaxAllocHeap() >= 12 * 1024) {
          // The pinned SDK exposes repeated fields only as a copy: at most
          // 8192 header bytes + 64 pairs, only on this cold 401 path, released
          // before retrying. Do not copy headers for successful feed requests.
          const auto headers = http.getHeaders();
          if (std::any_of(headers.begin(), headers.end(), [](const auto& header) {
                return header.first == "www-authenticate" && isBasicChallenge(header.second);
              })) {
            sink.diagnostics->basicChallenge = true;
          }
        }
      }
      sink.diagnostics->challengeComplete = status == 401 && !challengeRejected && http.responseComplete();
    }
    if (sink.options->cookies && currentParsed) storeCookies(http, currentOrigin, *sink.options->cookies);
    if (http.aborted()) return HttpDownloader::ABORTED;
    if (status == 401 || status == 403) return HttpDownloader::UNAUTHORIZED;
    if (sink.rangeIgnored) {
      LOG_DBG("HTTP", "Server ignored range request; restarting download");
      return HttpDownloader::HTTP_ERROR;
    }
    if (sink.invalidResponse) return HttpDownloader::HTTP_ERROR;
    if (status < 0) {
      sink.retryable = !http.callbackAborted();
      LOG_ERR("HTTP", "wolfSSL request failed: %s", UrlUtils::forLog(currentUrl).c_str());
      logNetworkState("wolfSSL request failure");
      return HttpDownloader::HTTP_ERROR;
    }

    if (isRedirect(status)) {
      const std::string location = http.getHeader("location");
      if (location.empty()) {
        LOG_ERR("HTTP", "Redirect missing Location header");
        return HttpDownloader::HTTP_ERROR;
      }

      const std::string redirectUrl = HttpRedirectPolicy::buildRedirectUrl(currentUrl, location);
      HttpRedirectPolicy::Url redirect;
      if (!HttpRedirectPolicy::parseUrl(redirectUrl, redirect)) {
        LOG_ERR("HTTP", "Rejected redirect with unsupported Location");
        return HttpDownloader::HTTP_ERROR;
      }
      if (currentParsed && !HttpRedirectPolicy::isAllowedRedirect(currentOrigin, redirect)) {
        LOG_ERR("HTTP", "Rejected HTTPS downgrade redirect to %s", redirect.host.c_str());
        return HttpDownloader::HTTP_ERROR;
      }
      if (sink.options->session) sink.options->session->reset();
      currentUrl = redirectUrl;
      LOG_DBG("HTTP", "Redirecting to: %s", redirect.host.c_str());
      continue;
    }

    if (!prepared &&
        !prepareResponse(sink, status, http.getHeader("content-range"), http.hasContentLength(),
                         http.getContentLength(), responseValidator(http), responseDisposition(http, sink))) {
      LOG_ERR("HTTP", "Rejected response: %d", status);
      return HttpDownloader::HTTP_ERROR;
    }
    if (http.callbackAborted()) {
      LOG_ERR("HTTP", "Write failed after %zu/%zu bytes", sink.downloaded, sink.total);
      if (!*fileErrorStep) fileErrorStep = "write";
      return HttpDownloader::FILE_ERROR;
    }
    if (!http.responseComplete() || (sink.total && sink.downloaded != sink.total)) {
      sink.retryable = true;
      LOG_ERR("HTTP", "Incomplete: got %zu of %zu bytes", sink.downloaded, sink.total);
      return HttpDownloader::HTTP_ERROR;
    }

    if (!hasExpectedSize(sink)) return HttpDownloader::HTTP_ERROR;
    progressNotifier.notify(sink.downloaded, true);
    if (isCancelRequested(sink.cancelFlag, sink.shouldCancel)) return HttpDownloader::ABORTED;
    if (sink.options->finalUrl) *sink.options->finalUrl = currentUrl;
    if (sink.options->session &&
        !retainHttpSessionFraming(http.hasContentLength(), http.getHeader("transfer-encoding")))
      sink.options->session->reset();
    sessionGuard.success = true;
    return HttpDownloader::OK;
  }

  LOG_ERR("HTTP", "Redirect limit exceeded");
  return HttpDownloader::HTTP_ERROR;
}
#endif

HttpDownloader::DownloadError runGetDefault(const std::string& url, const std::string& username,
                                            const std::string& password,
                                            const HttpRedirectPolicy::Url& credentialOrigin, const bool hasCredentials,
                                            Sink& sink, const size_t bufferSize) {
  std::string currentUrl = url;

  for (uint16_t hop = 0; hop <= sink.options->maxRedirects; ++hop) {
    if (isCancelRequested(sink.cancelFlag, sink.shouldCancel)) return HttpDownloader::ABORTED;
    if (!acceptsUrl(sink, currentUrl)) return HttpDownloader::HTTP_ERROR;
    if (sink.diagnostics) *sink.diagnostics = {};
    HttpRedirectPolicy::Url currentOrigin;
    const bool currentParsed = HttpRedirectPolicy::parseUrl(currentUrl, currentOrigin);
    const bool sendAuthorization =
        currentParsed && HttpRedirectPolicy::shouldSendAuthorization(currentOrigin, credentialOrigin, hasCredentials);
    ResponseHeaders responseHeaders;
    responseHeaders.captureDisposition = static_cast<bool>(sink.prepareDestination);

    esp_http_client_config_t config = {};
    config.url = currentUrl.c_str();
    config.buffer_size = sink.options->httpReceiveBufferSize ? sink.options->httpReceiveBufferSize : HTTP_RX_BUF;
    config.buffer_size_tx = HTTP_TX_BUF;
    config.timeout_ms = sink.options->timeoutMs ? static_cast<int>(sink.options->timeoutMs) : HTTP_TIMEOUT_MS;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.keep_alive_enable = false;
    config.event_handler = captureLocationHeader;
    config.user_data = &responseHeaders;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
      LOG_ERR("HTTP", "Client init failed");
      logNetworkState("Client init failure");
      return HttpDownloader::HTTP_ERROR;
    }

    setRequestHeaders(client, username, password, sink.resumeOffset, sendAuthorization);
    if (sink.headers && currentParsed &&
        HttpRedirectPolicy::shouldSendAuthorization(currentOrigin, credentialOrigin, true)) {
      for (const auto& h : *sink.headers) esp_http_client_set_header(client, h.first.c_str(), h.second.c_str());
    }
    if (sink.resumeOffset && !sink.validator.empty())
      esp_http_client_set_header(client, "If-Range", sink.validator.c_str());

    if (sink.diagnostics) {
      sink.diagnostics->attempted = true;
      sink.diagnostics->authorizationOriginMatched =
          currentParsed && HttpRedirectPolicy::sameOrigin(currentOrigin, credentialOrigin);
      sink.diagnostics->authorizationWithheld = hasCredentials && !sendAuthorization;
    }
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
      LOG_ERR("HTTP", "Open failed: %s", esp_err_to_name(err));
      sink.retryable = true;
      if (sink.diagnostics) {
        int tlsErr = 0, tlsFlags = 0;
        esp_http_client_get_and_clear_last_tls_error(client, &tlsErr, &tlsFlags);
        sink.diagnostics->openError = static_cast<int>(err);
        sink.diagnostics->tlsError = tlsErr < 0 ? -tlsErr : tlsErr;
      }
      logTlsError(client, "Open failure");
      logNetworkState("Open failure");
      esp_http_client_cleanup(client);
      return HttpDownloader::HTTP_ERROR;
    }

    int64_t responseLength = esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    if (status > 0) sink.status = status;
    if (sink.diagnostics) sink.diagnostics->status = status;
    if (responseLength < 0) {
      LOG_ERR("HTTP", "Fetch headers failed: %lld", static_cast<long long>(responseLength));
      sink.retryable = true;
      logNetworkState("Fetch headers failure");
      esp_http_client_cleanup(client);
      return HttpDownloader::HTTP_ERROR;
    }

    if (status == 401 || status == 403) {
      if (sink.diagnostics) sink.diagnostics->basicChallenge = responseHeaders.basicChallenge;
      if (status == 401 && sink.options->authChallenge) {
        // Small fixed chunk; a hostile authentication document cannot grow RAM.
        uint8_t challenge[128];
        size_t received = 0;
        bool accepted = true;
        while (accepted && !esp_http_client_is_complete_data_received(client)) {
          if (isCancelRequested(sink.cancelFlag, sink.shouldCancel)) {
            esp_http_client_cleanup(client);
            return HttpDownloader::ABORTED;
          }
          const int count = esp_http_client_read(client, reinterpret_cast<char*>(challenge), sizeof(challenge));
          if (count <= 0) break;
          accepted = size_t(count) <= 8192 - received && sink.options->authChallenge(challenge, size_t(count));
          received += size_t(count);
        }
        if (sink.diagnostics)
          sink.diagnostics->challengeComplete = accepted && esp_http_client_is_complete_data_received(client);
      }
      esp_http_client_cleanup(client);
      return HttpDownloader::UNAUTHORIZED;
    }
    if (isRedirect(status)) {
      if (responseHeaders.location.empty()) {
        LOG_ERR("HTTP", "Redirect missing Location header");
        logNetworkState("Redirect missing Location");
        esp_http_client_cleanup(client);
        return HttpDownloader::HTTP_ERROR;
      }

      const std::string redirectUrl = HttpRedirectPolicy::buildRedirectUrl(currentUrl, responseHeaders.location);
      HttpRedirectPolicy::Url redirect;
      if (!HttpRedirectPolicy::parseUrl(redirectUrl, redirect)) {
        LOG_ERR("HTTP", "Rejected redirect with unsupported Location");
        esp_http_client_cleanup(client);
        return HttpDownloader::HTTP_ERROR;
      }
      if (currentParsed && !HttpRedirectPolicy::isAllowedRedirect(currentOrigin, redirect)) {
        LOG_ERR("HTTP", "Rejected HTTPS downgrade redirect to %s", redirect.host.c_str());
        esp_http_client_cleanup(client);
        return HttpDownloader::HTTP_ERROR;
      }
      currentUrl = redirectUrl;
      LOG_DBG("HTTP", "Redirecting to: %s", redirect.host.c_str());
      esp_http_client_cleanup(client);
      continue;
    }

    if (static_cast<uint64_t>(responseLength) > std::numeric_limits<size_t>::max() ||
        !prepareResponse(sink, status, responseHeaders.range, responseLength > 0, static_cast<size_t>(responseLength),
                         responseHeaders.validator, responseHeaders.disposition)) {
      LOG_ERR("HTTP", "Rejected response: %d", status);
      esp_http_client_cleanup(client);
      return HttpDownloader::HTTP_ERROR;
    }
#ifdef ESP_ERR_HTTP_EAGAIN
    err = esp_http_client_set_timeout_ms(client, HTTP_READ_POLL_TIMEOUT_MS);
    if (err != ESP_OK) {
      LOG_ERR("HTTP", "Failed to set read timeout: %s", esp_err_to_name(err));
      esp_http_client_cleanup(client);
      return HttpDownloader::HTTP_ERROR;
    }
#endif

    auto buffer = makeUniqueNoThrow<char[]>(bufferSize);
    if (!buffer) {
      LOG_ERR("HTTP", "Failed to allocate %zu byte download buffer", bufferSize);
      logNetworkState("Download buffer allocation failure");
      esp_http_client_cleanup(client);
      return HttpDownloader::HTTP_ERROR;
    }

    ProgressNotifier progressNotifier(sink.progress);
    progressNotifier.setTotal(sink.total);
#ifdef ESP_ERR_HTTP_EAGAIN
    uint32_t lastReadMs = millis();
#endif
    while (true) {
      if (isCancelRequested(sink.cancelFlag, sink.shouldCancel)) {
        esp_http_client_cleanup(client);
        return HttpDownloader::ABORTED;
      }

      const int bytesRead = esp_http_client_read(client, buffer.get(), bufferSize);
      if (bytesRead < 0) {
#ifdef ESP_ERR_HTTP_EAGAIN
        if (bytesRead == -ESP_ERR_HTTP_EAGAIN) {
          const uint32_t idleMs = millis() - lastReadMs;
          if (idleMs >= DOWNLOAD_IDLE_TIMEOUT_MS) {
            sink.retryable = true;
            logDownloadState("Read timed out", sink.downloaded, sink.total, idleMs);
            esp_http_client_cleanup(client);
            return HttpDownloader::HTTP_ERROR;
          }
          delay(1);
          continue;
        }
#endif
        LOG_ERR("HTTP", "Read error after %zu/%zu bytes", sink.downloaded, sink.total);
        sink.retryable = true;
        logNetworkState("Read error");
        esp_http_client_cleanup(client);
        return HttpDownloader::HTTP_ERROR;
      }
      if (bytesRead == 0) break;

      if (!acceptsBody(sink, static_cast<size_t>(bytesRead))) {
        LOG_ERR("HTTP", "Response exceeds download size policy");
        sink.invalidResponse = true;
        esp_http_client_cleanup(client);
        return HttpDownloader::HTTP_ERROR;
      }
      if (!sink.write(reinterpret_cast<const uint8_t*>(buffer.get()), static_cast<size_t>(bytesRead))) {
        if (sink.diagnostics) sink.diagnostics->callbackRejected = true;
        LOG_ERR("HTTP", "Write failed after %zu/%zu bytes", sink.downloaded, sink.total);
        logNetworkState("Write failure");
        esp_http_client_cleanup(client);
        if (!*fileErrorStep) fileErrorStep = "write";
        return HttpDownloader::FILE_ERROR;
      }

      sink.downloaded += static_cast<size_t>(bytesRead);
#ifdef ESP_ERR_HTTP_EAGAIN
      lastReadMs = millis();
#endif
      if (sink.total > 0 && sink.total <= PROGRESS_UPDATE_BYTES) {
      }
      progressNotifier.notify(sink.downloaded, false);
      if (sink.total > 0 && sink.downloaded >= sink.total) break;
      delay(0);
    }

    const bool complete = esp_http_client_is_complete_data_received(client);
    esp_http_client_cleanup(client);
    progressNotifier.notify(sink.downloaded, true);
    if (!complete || (sink.total && sink.downloaded != sink.total)) {
      sink.retryable = true;
      LOG_ERR("HTTP", "Incomplete: got %zu of %zu bytes", sink.downloaded, sink.total);
      logNetworkState("Incomplete transfer");
      return HttpDownloader::HTTP_ERROR;
    }

    if (!hasExpectedSize(sink)) return HttpDownloader::HTTP_ERROR;
    if (isCancelRequested(sink.cancelFlag, sink.shouldCancel)) return HttpDownloader::ABORTED;
    if (sink.options->finalUrl) *sink.options->finalUrl = currentUrl;
    return HttpDownloader::OK;
  }

  LOG_ERR("HTTP", "Redirect limit exceeded");
  logNetworkState("Redirect limit exceeded");
  return HttpDownloader::HTTP_ERROR;
}

HttpDownloader::DownloadError runGet(const std::string& url, const std::string& username, const std::string& password,
                                     const std::string_view authorizationOrigin, Sink& sink, const size_t bufferSize,
                                     const HttpDownloader::Transport transport) {
  HttpRedirectPolicy::Url credentialOrigin;
  const std::string_view credentialUrl = authorizationOrigin.empty() ? std::string_view(url) : authorizationOrigin;
  const bool originValid = HttpRedirectPolicy::parseUrl(credentialUrl, credentialOrigin);
  // A username alone is a valid Basic login ("user:"): Standard Ebooks asks
  // Patrons Circle members for their email with an empty password.
  const bool hasCredentials = !username.empty() && originValid;
#if defined(FREEINK_NET_WOLFSSL) || defined(FREEINK_NET_EXTERNAL_TLS)
  if (transport == HttpDownloader::Transport::WOLFSSL) {
    return runGetWolfSsl(url, username, password, credentialOrigin, hasCredentials, sink, bufferSize);
  }
#else
  (void)transport;
#endif
  return runGetDefault(url, username, password, credentialOrigin, hasCredentials, sink, bufferSize);
}
}  // namespace

bool HttpDownloader::fetchUrl(const std::string& url, Stream& outContent, const std::string& username,
                              const std::string& password) {
  return fetchUrl(
      url, [&outContent](const uint8_t* data, size_t len) { return outContent.write(data, len) == len; }, username,
      password);
}

bool HttpDownloader::fetchUrl(const std::string& url, std::string& outContent, const std::string& username,
                              const std::string& password) {
  outContent.clear();
  return fetchUrl(
      url,
      [&outContent](const uint8_t* data, size_t len) {
        outContent.append(reinterpret_cast<const char*>(data), len);
        return true;
      },
      username, password);
}

bool HttpDownloader::fetchUrl(const std::string& url, const DataCallback& onData, const std::string& username,
                              const std::string& password) {
  return streamUrl(url, onData, nullptr, username, password) == OK;
}

HttpDownloader::DownloadError HttpDownloader::streamUrl(const std::string& url, const DataCallback& onData,
                                                        ProgressCallback progress, const std::string& username,
                                                        const std::string& password, DownloadOptions options,
                                                        HttpRequestDiagnostics* diagnostics) {
  if (diagnostics) *diagnostics = {};
  if (options.finalUrl) options.finalUrl->clear();
  SessionGuard sessionGuard{options.session, options.finalUrl};
  if (options.transport != Transport::WOLFSSL && options.session) options.session->reset();
  WifiPowerSaveGuard wifiPowerSaveGuard;
  (void)wifiPowerSaveGuard;

  if (!onData) {
    LOG_ERR("HTTP", "Fetch failed: missing data callback");
    return HTTP_ERROR;
  }

  Sink sink;
  sink.options = &options;
  sink.diagnostics = diagnostics;
  sink.headers = options.headers;
  sink.write = onData;
  sink.progress = std::move(progress);
  sink.shouldCancel = std::move(options.shouldCancel);
  const size_t bufferSize = options.bufferSize > 0 ? options.bufferSize : DEFAULT_DOWNLOAD_BUFFER_SIZE;
  const auto result = runGet(url, username, password, options.authorizationOrigin, sink, bufferSize, options.transport);
  // The guard reads success in its destructor to discard failed sessions and their final URLs.
  // cppcheck-suppress unreadVariable
  sessionGuard.success = result == OK;
  return result;
}

HttpDownloader::DownloadError HttpDownloader::downloadToFile(const std::string& url, const std::string& destPath,
                                                             ProgressCallback progress, bool* cancelFlag,
                                                             const std::string& username, const std::string& password,
                                                             DownloadOptions options) {
  if (options.finalUrl) options.finalUrl->clear();
  if (options.failure) *options.failure = {};
  SessionGuard sessionGuard{options.session, options.finalUrl};
  if (options.transport != Transport::WOLFSSL && options.session) options.session->reset();
  WifiPowerSaveGuard wifiPowerSaveGuard;
  (void)wifiPowerSaveGuard;

  const size_t bufferSize = options.bufferSize > 0 ? options.bufferSize : DEFAULT_DOWNLOAD_BUFFER_SIZE;
  if (options.useServerFilename && !options.stageAsPart) {
    LOG_ERR("HTTP", "Server filenames require staged replacement");
    fileErrorStep = "options";
    return FILE_ERROR;
  }
  std::string destination = destPath;
  if (options.resolvedPath) *options.resolvedPath = destination;
  fileErrorStep = "";
  if (options.stageAsPart && !FilePublication::recover()) {
    LOG_ERR("HTTP", "Interrupted transfer recovery failed");
    fileErrorStep = "recover";
    return FILE_ERROR;
  }
  std::string writePath = destination;
  if (!options.useServerFilename && options.stageAsPart &&
      !FilePublication::stagePath(destination, "http-download", writePath)) {
    LOG_ERR("HTTP", "Cannot prepare the staging folder for %s", destination.c_str());
    fileErrorStep = "stage";
    return FILE_ERROR;
  }
  bool outputPrepared = !options.useServerFilename;
  size_t resumeOffset = 0;
  if (outputPrepared && options.resumePartial && Storage.exists(writePath.c_str())) {
    FsFile existingFile;
    if (Storage.openFileForRead("HTTP", writePath.c_str(), existingFile)) {
      const size_t existingSize = existingFile.fileSize();
      if (!existingFile.close()) {
        LOG_ERR("HTTP", "Could not close partial file before resuming");
        fileErrorStep = "partial";
        return FILE_ERROR;
      }
      resumeOffset = existingSize;
    }
  }

  // A part kept by an earlier failed call for this same staged file, with the
  // version it belongs to: carry on from it (the bytes after it are rewritten).
  bool carryOn = false;
  if (outputPrepared && resumeOffset == 0 && options.resumePoint && options.resumePoint->bytes > 0 &&
      !options.resumePoint->validator.empty() && options.resumePoint->path == writePath) {
    FsFile existingFile;
    if (Storage.openFileForRead("HTTP", writePath.c_str(), existingFile)) {
      const size_t existingSize = existingFile.fileSize();
      if (!existingFile.close()) {
        LOG_ERR("HTTP", "Could not close partial file before resuming");
        fileErrorStep = "partial";
        return FILE_ERROR;
      }
      if (existingSize >= options.resumePoint->bytes) {
        resumeOffset = options.resumePoint->bytes;
        carryOn = true;
        LOG_INF("HTTP", "Carrying on the saved download at byte %zu", resumeOffset);
      }
    }
  }

  if (outputPrepared && resumeOffset == 0 && Storage.exists(writePath.c_str())) {
    Storage.remove(writePath.c_str());
  }

  Sink sink;
  sink.options = &options;
  sink.headers = options.headers;
  sink.progress = std::move(progress);
  sink.cancelFlag = cancelFlag;
  sink.shouldCancel = std::move(options.shouldCancel);
  sink.resumeOffset = resumeOffset;
  if (carryOn) sink.validator = options.resumePoint->validator;  // sent as If-Range

  if (options.useServerFilename) {
    sink.prepareDestination = [&](std::string_view disposition) {
      std::string name;
      const bool hasServerName = HttpDownloadFilename::parse(disposition, name);
      if (outputPrepared) {
        // A resumed response may omit Content-Disposition. If supplied, its
        // valid name must agree with the first response; never change identity
        // or append bytes to a different book mid-transfer.
        if (hasServerName) {
          const size_t slash = destination.rfind('/');
          if (name != destination.substr(slash == std::string::npos ? 0 : slash + 1)) {
            LOG_ERR("HTTP", "Server filename changed during download");
            sink.destinationError = HTTP_ERROR;
            return false;
          }
        }
        return true;
      }
      if (hasServerName) {
        const size_t slash = destPath.rfind('/');
        destination.assign(destPath, 0, slash == std::string::npos ? 0 : slash + 1);
        destination += name;
      } else {
        LOG_INF("HTTP", "Using generated filename: server name missing or unsafe");
      }
      if (options.resolvedPath) *options.resolvedPath = destination;
      if (!FilePublication::recover()) {
        fileErrorStep = "recover";
        sink.destinationError = FILE_ERROR;
        return false;
      }
      if (Storage.exists(destination.c_str()) && options.overwriteApprovedPath != destination) {
        sink.destinationError = FILE_EXISTS;
        return false;
      }
      if (!FilePublication::stagePath(destination, "http-download", writePath)) {
        fileErrorStep = "stage";
        sink.destinationError = FILE_ERROR;
        return false;
      }
      // Cross-session partials have no retained validator; start fresh. In-call
      // reconnects below keep the path, version validator and exact byte offset.
      if (Storage.exists(writePath.c_str()) && !Storage.remove(writePath.c_str())) {
        LOG_ERR("HTTP", "Could not restart partial download");
        fileErrorStep = "partial";
        sink.destinationError = FILE_ERROR;
        return false;
      }
      outputPrepared = true;
      return true;
    };
  }

  FsFile file;
  bool fileOpen = false;
  bool checkpointFailed = false;
  // Bytes known to be on the card (synced). The card is synced every
  // CHECKPOINT_BYTES rather than after every network buffer: a sync rewrites
  // the directory entry and both FAT copies, so syncing each 1 KB buffer turned
  // a 16 MB book into tens of thousands of small SD writes to the same few
  // sectors, held the shared SPI bus away from the display and wore out the
  // card's patience (writes started failing after a few MB on an X3). The
  // file's own 32 KB growth syncs are turned off for the same reason (see
  // openOutputFile), so a 16 MB book is about 66 syncs instead of about 530.
  constexpr size_t CHECKPOINT_BYTES = 256 * 1024;
  size_t syncedBytes = 0;
  size_t unsyncedBytes = 0;
  // After a failed SD write, the next attempt reopens the file at syncedBytes
  // (overwriting anything after it) instead of appending.
  bool reopenAtSynced = carryOn;
  // Failed SD writes are retried from the last synced byte. A card that fails
  // now and then (a long busy spell, a dip in the supply while Wi-Fi sends)
  // keeps going as long as it saves more between failures; one that fails at
  // the same point MAX_STUCK_WRITE_RETRIES times in a row, or too often in all,
  // ends the download. The wait before each retry grows, giving the card time.
  constexpr uint8_t MAX_STUCK_WRITE_RETRIES = 3;
  constexpr uint8_t MAX_WRITE_RETRIES = 40;
  uint8_t writeRetries = 0;
  uint8_t stuckWriteRetries = 0;
  size_t lastWriteFailureAt = 0;
#ifndef SIMULATOR
  bool spaceChecked = false;
#endif
  bool insufficientSpace = false;
  auto openOutputFile = [&]() {
    if (fileOpen) return true;
#ifndef SIMULATOR
    // The host storage shim does not expose card capacity.
    const size_t requiredTotal = options.expectedBytes ? options.expectedBytes : sink.total;
    if (options.checkFreeSpace && !spaceChecked && requiredTotal > 0) {
      spaceChecked = true;
      // Some SD transports cannot report capacity; let the write fail instead.
      const uint64_t totalBytes = Storage.totalBytes();
      if (totalBytes > 0 && requiredTotal > sink.resumeOffset) {
        const uint64_t usedBytes = Storage.usedBytes();
        const uint64_t freeBytes = totalBytes > usedBytes ? totalBytes - usedBytes : 0;
        // Existing destinations remain included in usedBytes: replacement
        // needs space for the entire staged payload beside the old source.
        const uint64_t neededBytes = requiredTotal - sink.resumeOffset;
        if (freeBytes < neededBytes) {
          LOG_ERR("HTTP", "Insufficient SD space: free=%llu required=%llu", static_cast<unsigned long long>(freeBytes),
                  static_cast<unsigned long long>(neededBytes));
          insufficientSpace = true;
          return false;
        }
      }
    }
#endif
    // Only with something to keep: a restart from 0 (the server sent the whole,
    // changed file) recreates the file below.
    if (reopenAtSynced && sink.resumeOffset > 0) {
      file = Storage.open(writePath.c_str(), O_WRONLY);
      if (file && !file.seekSet(sink.resumeOffset)) file.close();
    } else if (sink.resumeOffset > 0) {
      file = Storage.open(writePath.c_str(), O_WRONLY | O_APPEND);
    } else {
      fileOpen = Storage.openFileForWrite("HTTP", writePath.c_str(), file);
      if (!fileOpen) {
        LOG_ERR("HTTP", "Failed to open file for writing");
        fileErrorStep = "open";
        return false;
      }
    }
    fileOpen = file;
    if (!fileOpen) {
      LOG_ERR("HTTP", "Failed to open file for writing");
      fileErrorStep = "open";
      return false;
    }
#ifndef SIMULATOR                   // the simulator's storage shim has no growth syncs
    file.relaxGrowthCheckpoints();  // synced every CHECKPOINT_BYTES below instead
#endif
    return true;
  };

#ifdef SIMULATOR
  // Test hook state: the last multiple of ..._EVERY bytes whose write failed.
  size_t simFailedMultiple = 0;
#endif
  sink.write = [&](const uint8_t* data, size_t len) {
    if (!openOutputFile()) return false;
    if (len == 0) return true;
#ifdef SIMULATOR
    // Test hook: the first N downloads fail their first SD write, as a card
    // that stops answering for a moment (seen once on an X3).
    static int simWriteFailures = std::getenv("CROSSINK_SIM_FAIL_DOWNLOAD_WRITES")
                                      ? std::atoi(std::getenv("CROSSINK_SIM_FAIL_DOWNLOAD_WRITES"))
                                      : 0;
    if (simWriteFailures > 0 && sink.downloaded == sink.resumeOffset) {
      --simWriteFailures;
      fileErrorStep = "write";
      LOG_ERR("HTTP", "Simulated SD write failure");
      return false;
    }
    // Test hook: every write at or past this byte fails, as a card that stops
    // taking a large book at the same point each time (an X3, 2026-12-12).
    // ..._FROM_TIMES=N stops failing after N failed writes (a card that recovers).
    static const char* simWriteLimit = std::getenv("CROSSINK_SIM_FAIL_DOWNLOAD_WRITES_FROM");
    static int simLimitFailures = std::getenv("CROSSINK_SIM_FAIL_DOWNLOAD_WRITES_FROM_TIMES")
                                      ? std::atoi(std::getenv("CROSSINK_SIM_FAIL_DOWNLOAD_WRITES_FROM_TIMES"))
                                      : -1;
    if (simWriteLimit && simLimitFailures != 0 && sink.downloaded + len > std::strtoull(simWriteLimit, nullptr, 10)) {
      if (simLimitFailures > 0) --simLimitFailures;
      fileErrorStep = "write";
      checkpointFailed = true;  // as a real failed write below, so it is retried
      LOG_ERR("HTTP", "Simulated SD write failure at byte %zu", sink.downloaded);
      return false;
    }
    // Test hook: one write fails each time the book passes another multiple of
    // this many bytes, then the card works again (a card that fails now and
    // then on a long download; an X3 at low battery, 2026-12-12).
    static const char* simWriteEvery = std::getenv("CROSSINK_SIM_FAIL_DOWNLOAD_WRITES_EVERY");
    if (simWriteEvery) {
      const size_t every = std::strtoull(simWriteEvery, nullptr, 10);
      const size_t multiple = every ? (sink.downloaded + len) / every : 0;
      if (multiple > simFailedMultiple) {
        simFailedMultiple = multiple;
        fileErrorStep = "write";
        checkpointFailed = true;
        LOG_ERR("HTTP", "Simulated passing SD write failure at byte %zu", sink.downloaded);
        return false;
      }
    }
#endif
    if (data && file.write(data, len) == len) {
      unsyncedBytes += len;
      if (unsyncedBytes < CHECKPOINT_BYTES) return true;
      if (file.sync()) {
        syncedBytes = sink.downloaded + len;
        unsyncedBytes = 0;
        return true;
      }
      fileErrorStep = "sync";
    } else {
      fileErrorStep = "write";
    }
    checkpointFailed = true;
    LOG_ERR("HTTP", "Failed to checkpoint downloaded bytes");
    return false;
  };

  DownloadError result = HTTP_ERROR;
  HttpDownloadResume::RetryBudget budget;
  do {
    if (isCancelRequested(sink.cancelFlag, sink.shouldCancel)) {
      result = ABORTED;
      break;
    }
    const size_t before = sink.resumeOffset;
    sink.downloaded = before;
    syncedBytes = before;
    unsyncedBytes = 0;
    sink.rangeIgnored = sink.retryable = sink.invalidResponse = false;
    sink.responseEnd = 0;
    sink.status = 0;
    result = runGet(url, username, password, options.authorizationOrigin, sink, bufferSize, options.transport);
    if (sink.destinationError != OK) result = sink.destinationError;
    if (fileOpen) {
      const bool synced = file.sync();
      const bool closed = file.close();
      fileOpen = false;
      if (synced && closed) {
        syncedBytes = sink.downloaded;
      } else {
        LOG_ERR("HTTP", "Failed to finish downloaded file");
        fileErrorStep = "close";
        result = FILE_ERROR;
      }
    }
    if (result == FILE_ERROR && checkpointFailed) {
      uint8_t code = 0;
      uint32_t data = 0;
#ifndef SIMULATOR
      Storage.lastCardError(code, data);
#endif
      LOG_ERR("HTTP", "SD %s failed at byte %zu (synced %zu): card error 0x%02X data 0x%02X", fileErrorStep,
              sink.downloaded, syncedBytes, static_cast<unsigned>(code), static_cast<unsigned>(data));
      if (options.failure) {
        options.failure->cardWriteFailures = static_cast<uint8_t>(writeRetries + 1);
        options.failure->cardErrorCode = code;
        options.failure->cardErrorData = data;
      }
      // More saved since the last failure: the card recovered in between.
      if (writeRetries == 0 || syncedBytes > lastWriteFailureAt) stuckWriteRetries = 0;
      lastWriteFailureAt = syncedBytes;
    }
    if (result == FILE_ERROR && checkpointFailed && !insufficientSpace && !sink.validator.empty() &&
        stuckWriteRetries < MAX_STUCK_WRITE_RETRIES && writeRetries < MAX_WRITE_RETRIES &&
        !isCancelRequested(sink.cancelFlag, sink.shouldCancel)) {
      // A failed SD write (a busy or briefly unresponsive card) does not lose
      // the download: continue from the last synced byte with a Range request
      // for the same version (If-Range), on a fresh file handle.
      ++writeRetries;
      ++stuckWriteRetries;
      checkpointFailed = false;
      reopenAtSynced = true;
      sink.resumeOffset = syncedBytes;
      LOG_INF("HTTP", "SD write failed; resuming at byte %zu (retry %u, %u here)", syncedBytes, writeRetries,
              stuckWriteRetries);
      // 0.5, 1.5, 3 s: short for a card that was only busy, longer for one that
      // failed here before. Cancellable.
      const unsigned waitSteps = stuckWriteRetries == 1 ? 25 : stuckWriteRetries == 2 ? 75 : 150;
      for (unsigned i = 0; i < waitSteps; ++i) {
        if (isCancelRequested(sink.cancelFlag, sink.shouldCancel)) break;
        delay(20);
      }
      continue;
    }
    if (result != HTTP_ERROR || (!sink.retryable && !sink.rangeIgnored)) break;
    if (sink.rangeIgnored || (sink.downloaded > 0 && sink.validator.empty())) {
      // Without a version validator, reconnecting must restart to avoid mixing revisions.
      // Close before reopening: SdFat permits only one handle per path.
      if (Storage.exists(writePath.c_str()) && !Storage.remove(writePath.c_str())) {
        LOG_ERR("HTTP", "Failed to restart partial download");
        fileErrorStep = "partial";
        result = FILE_ERROR;
        break;
      }
      sink.downloaded = sink.total = 0;
#ifndef SIMULATOR
      spaceChecked = false;
#endif
    }
    if (!budget.again(before, sink.downloaded) || budget.attempts >= (options.maxAttempts ? options.maxAttempts : 1))
      break;
    sink.resumeOffset = sink.downloaded;
    LOG_INF("HTTP", "Retrying download at byte %zu (attempt %u)", sink.resumeOffset, budget.attempts + 1);
    // Short, cancellable backoff on stalled connections; no extra task/buffer.
    for (unsigned i = 0; i < 10; ++i) {
      if (isCancelRequested(sink.cancelFlag, sink.shouldCancel)) break;
      delay(20);
    }
  } while (true);
  if (insufficientSpace) result = INSUFFICIENT_SPACE;
  if (options.resumePoint) options.resumePoint->bytes = 0;  // set again below only if a part is kept
  if (options.failure) {
    options.failure->received = sink.downloaded;
    options.failure->total = sink.total;
  }

  // Why an HTTP_ERROR failed, for the message the reader shows.
  const auto noteFailure = [&](const FailureCause known) {
    if (!options.failure) return;
    FailureCause cause = known;
    const int status = sink.status;
    if (cause == FailureCause::NONE) {
      if (status == 404 || status == 410) {
        cause = FailureCause::NOT_FOUND;
      } else if (status >= 500) {
        cause = FailureCause::SERVER_ERROR;
      } else if (sink.responded) {
        cause = FailureCause::CONNECTION_LOST;
      } else if (status >= 300) {
        cause = FailureCause::HTTP_STATUS;
      } else if (status == 0) {
        cause = FailureCause::UNREACHABLE;
      }
    }
    options.failure->cause = cause;
    options.failure->status = status;
  };

  if (result != OK) {
    if (result == HTTP_ERROR) noteFailure(FailureCause::NONE);
    LOG_ERR("HTTP", "Transfer failed: error=%d downloaded=%zu expected=%zu preservePartial=%d resumePartial=%d",
            static_cast<int>(result), sink.downloaded, sink.total, options.preservePartial, options.resumePartial);
    const bool keepPaused = result == ABORTED && options.keepPartialOnAbort && *options.keepPartialOnAbort &&
                            !checkpointFailed && outputPrepared;
    // Lost connection or a card that stopped taking writes: what is synced is
    // good, so keep it for the caller's retry. Only with a validator, so the
    // retry can ask for this exact version, and never for a cancel.
    const bool keepForRetry = options.resumePoint && outputPrepared && !options.useServerFilename && syncedBytes > 0 &&
                              !sink.validator.empty() && !sink.invalidResponse && !sink.rangeIgnored &&
                              (result == HTTP_ERROR || (result == FILE_ERROR && checkpointFailed));
    if (keepPaused) {
      LOG_INF("HTTP", "Paused at byte %zu; the partial file is kept", sink.downloaded);
    } else if (keepForRetry) {
      options.resumePoint->bytes = syncedBytes;
      options.resumePoint->validator = sink.validator;
      options.resumePoint->path = writePath;
      LOG_INF("HTTP", "Kept %zu saved bytes for a retry", syncedBytes);
    } else if (outputPrepared && (result == ABORTED || !options.preservePartial || checkpointFailed)) {
      if (!Storage.remove(writePath.c_str())) LOG_ERR("HTTP", "Could not remove uncheckpointed partial file");
    }
    return result;
  }

  if (sink.downloaded == 0) {
    LOG_ERR("HTTP", "Download failed: no data received");
    noteFailure(FailureCause::DAMAGED);
    if (!options.preservePartial) {
      Storage.remove(writePath.c_str());
    }
    return HTTP_ERROR;
  }

  if (sink.total > 0 && sink.downloaded != sink.total) {
    LOG_ERR("HTTP", "Size mismatch: got %zu, expected %zu", sink.downloaded, sink.total);
    noteFailure(FailureCause::CONNECTION_LOST);
    if (!options.preservePartial) {
      Storage.remove(writePath.c_str());
    }
    return HTTP_ERROR;
  }

  if ((options.validate && !options.validate(writePath)) ||
      (options.validateWithContext && !options.validateWithContext(writePath, options.validationContext))) {
    LOG_ERR("HTTP", "Downloaded file failed validation: %s", writePath.c_str());
    noteFailure(FailureCause::DAMAGED);
    Storage.remove(writePath.c_str());
    return HTTP_ERROR;
  }

  if (isCancelRequested(sink.cancelFlag, sink.shouldCancel)) {
    Storage.remove(writePath.c_str());
    return ABORTED;
  }
  if (options.stageAsPart &&
      !FilePublication::publish(writePath.c_str(), destination.c_str(), true, options.requireBackupCleanup)) {
    LOG_ERR("HTTP", "Could not move the download into place: %s", destination.c_str());
    fileErrorStep = "publish";
    return FILE_ERROR;
  }

  sessionGuard.success = true;
  return OK;
}

const char* HttpDownloader::lastFileErrorStep() { return fileErrorStep; }
