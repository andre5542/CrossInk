#pragma once

#include <string>

#include "network/StatsUploadClient.h"

/**
 * Clippings sync with a Storyteller server (the fork's annotation API).
 *
 * ClippingsUpload routes here when the sync server is Storyteller, so the
 * existing Sync Clippings flows work unchanged:
 *
 *   GET /api/v2/server/capabilities          is "annotations" there? (once per boot)
 *   PUT /api/v3/annotations                  send clippings and deletions
 *   GET /api/v3/annotations/changes?book=    highlights from other devices
 *
 * Each clipping keeps the sync id it already has; as a UUID it is the
 * annotation's id on the server, so a clipping that comes back is recognised
 * and never added twice. Clippings from other devices land in the book's
 * clippings list; notes without highlighted text are skipped.
 *
 * Bookmarks sync too (syncBookmarks, run by sync after the clippings): the
 * X3's bookmark file has no ids, so a record in the same directory keeps the
 * id the server knows each bookmark by. The X3 sends a bookmark as its
 * chapter plus its page's first words; bookmarks from other devices land at
 * their chapter and Readium progression.
 */
namespace StorytellerClippings {
using Result = StatsUploadClient::Result;
using Cancel = bool (*)(void*);

Result sync(const std::string& path, const std::string& document, Cancel cancel = nullptr, void* context = nullptr);
Result upload(const std::string& path, const std::string& document, Cancel cancel = nullptr, void* context = nullptr);
Result download(const std::string& path, const std::string& document, Cancel cancel = nullptr, void* context = nullptr);
Result syncBookmarks(const std::string& path, const std::string& document, Cancel cancel = nullptr,
                     void* context = nullptr);
// Ask the server again what it supports (after the sync server changes).
void forgetServer();

}  // namespace StorytellerClippings
