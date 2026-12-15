#pragma once
#include <ctime>
#include <string>
#include <string_view>
#include <vector>

#include "KOReaderSyncClient.h"

/**
 * Reading-position sync with a Storyteller server (storyteller-platform).
 *
 * KOReaderSyncClient routes its calls here when the sync server type is
 * Storyteller, so the reader's existing sync screens, smart sync and
 * auto-sync work unchanged. Differences from KOSync:
 *
 *   POST /api/v2/token                          sign in -> bearer token (kept in RAM)
 *   (or a token linked by code, kept obfuscated in koreader.json)
 *   GET  /api/v2/books?search=<title>           find the book the first time
 *   GET  /api/v3/books/<uuid>/progress?format=  remote position
 *   POST /api/v3/books/<uuid>/progress?format=  upload a position
 *
 * Positions travel as Storyteller progression documents whose reference is
 * the KOReader XPointer CrossInk already computes ("#crengine(<xpath>)");
 * the server converts it for the phone app's read-aloud and audiobook.
 *
 * Which Storyteller book a file is gets remembered in
 * /.crosspoint/storyteller_books.tsv: from the download link when the book
 * came from Storyteller's OPDS catalog, otherwise from a title search.
 */
namespace StorytellerSync {
using Error = KOReaderSyncClient::Error;

// Checks the linked token (GET /api/v2/user) or signs in with the password.
Error authenticate();

// Account linking by code (Storyteller's device flow):
//   POST /api/v2/device/start   -> a code to enter at verification_uri
//   POST /api/v2/device/token   -> polled until the user approves; returns a token
// The token replaces the password; it lasts as long as a web sign-in (30 days).
struct DeviceLink {
  std::string deviceCode;
  std::string userCode;
  std::string verificationUri;          // where to type userCode
  std::string verificationUriComplete;  // the same page with the code filled in (for a QR code)
  uint32_t intervalSeconds = 5;
  uint32_t expiresInSeconds = 900;
};
// LOST: no usable answer arrived (a dropped connection, a proxy error, a cut
// reply). The server may still have approved the code and used it up, so a
// later EXPIRED can mean the token was lost on the way rather than a timeout.
enum class LinkState : uint8_t { PENDING, LINKED, DENIED, EXPIRED, LOST, FAILED };

Error startDeviceLink(DeviceLink& out);
// One poll. LINKED stores the token (and the account name) in KOREADER_STORE.
// "slow_down" lengthens link.intervalSeconds and reads as PENDING.
LinkState pollDeviceLink(DeviceLink& link, Error& error);

// A bearer token for Storyteller's JSON API (the book record on the OPDS
// description page): the server takes Basic auth only on its OPDS routes, so
// an account signed in with a password needs a token there too. Reuses the
// token held for this boot (or the linked one); `renew` signs in again after
// the server rejected it.
Error bearerToken(bool renew, std::string& out);

// `hint` supplies the file name and title used to find the book the first time.
Error getProgress(const std::string& documentHash, const KOReaderMetadata* hint, KOReaderProgress& out);

Error updateProgress(const KOReaderProgress& progress);

// Remembers the Storyteller book behind a downloaded file when `url` is a
// Storyteller download link (/api/v2/books/<uuid>/files?format=...).
void rememberDownload(const std::string& url, const std::string& path);

// Forgets the Storyteller books saved under these file names (base names, as
// rememberDownload records them) after the files were deleted, so lists stop
// showing them as downloaded. Drops every map line of those books (any name
// or format line they had). Returns how many books were forgotten.
size_t forgetDownloads(const std::vector<std::string>& fileNames);

// Room for a download format ("ebook", "readaloud") plus its terminator.
constexpr size_t DOWNLOAD_FORMAT_LEN = 12;

// Splits a Storyteller download link into the book's uuid (37 bytes) and
// format (DOWNLOAD_FORMAT_LEN bytes, "ebook" when the link names none).
bool parseDownloadLink(std::string_view url, char* uuid, char* format);

// The reader only ever downloads Storyteller's plain ebook: read-aloud copies
// carry the narration and audiobooks are not readable. False when `url` is a
// Storyteller download link for another format; a link that names no format
// (the server would then send the read-aloud copy) gets "format=ebook" added.
// Other URLs are left alone and pass.
bool keepEbookOnly(std::string& url);

// Calls `visit` with the uuid, format and file name of every book in the
// download map from byte `offset` on, and returns the offset after the last
// full line. The map only grows, so callers can read just what was added since.
size_t forEachMappedBook(size_t offset,
                         void (*visit)(const char* uuid, const char* format, const char* fileName, void* context),
                         void* context);

// --- shared with other Storyteller features (clippings sync) ---

// The device id sent with positions and clippings ("http://<reader id>.local/").
void deviceUrl(char* out, size_t capacity);

// Unix seconds -> "2026-11-29T18:00:00.000Z".
void formatTimestamp(time_t seconds, char* out, size_t capacity);

// The Storyteller book behind a file: the download map first (by document
// hash or file name), then an exact title search. `uuid` takes 37 bytes and
// `format` DOWNLOAD_FORMAT_LEN.
Error findBook(const std::string& documentHash, const std::string& fileName, const std::string& title, char* uuid,
               char* format);

// One signed-in request; `pathAndQuery` starts with "/api/". A 2xx answer of
// up to maxBytes is stored at `responsePath` (the caller removes it); other
// answers are dropped. A non-empty body is sent as JSON. Returns the HTTP
// status, or a negative value when the request did not complete (`error` says
// why). `error` is OK whenever an HTTP answer arrived and could be stored.
int request(const char* method, const std::string& pathAndQuery, const std::string& body, const char* responsePath,
            size_t maxBytes, Error& error);

// Exposed for tests: "2026-11-29T18:00:00.123Z" -> Unix seconds, or -1.
int64_t parseIsoTimestamp(const char* value);
}  // namespace StorytellerSync
