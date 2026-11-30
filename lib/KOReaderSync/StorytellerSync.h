#pragma once
#include <string>

#include "KOReaderSyncClient.h"

/**
 * Reading-position sync with a Storyteller server (storyteller-platform).
 *
 * KOReaderSyncClient routes its calls here when the sync server type is
 * Storyteller, so the reader's existing sync screens, smart sync and
 * auto-sync work unchanged. Differences from KOSync:
 *
 *   POST /api/v2/token                          sign in -> bearer token (kept in RAM)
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

Error authenticate();

// `hint` supplies the file name and title used to find the book the first time.
Error getProgress(const std::string& documentHash, const KOReaderMetadata* hint, KOReaderProgress& out);

Error updateProgress(const KOReaderProgress& progress);

// Remembers the Storyteller book behind a downloaded file when `url` is a
// Storyteller download link (/api/v2/books/<uuid>/files?format=...).
void rememberDownload(const std::string& url, const std::string& path);

// Exposed for tests: "2026-11-29T18:00:00.123Z" -> Unix seconds, or -1.
int64_t parseIsoTimestamp(const char* value);
}  // namespace StorytellerSync
