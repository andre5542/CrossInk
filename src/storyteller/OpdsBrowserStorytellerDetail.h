#pragma once
// Helpers shared by OpdsBookBrowserActivity.cpp (upstream CrossInk) and the
// fork's Storyteller additions in OpdsBookBrowserStoryteller.cpp.

#include <Arduino.h>
#include <OpdsParser.h>
#include <StorytellerSync.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "OpdsServerStore.h"

namespace opds_storyteller {
inline std::string buildBookFilenameBase(const OpdsEntry& book, const OpdsFilenameFormat format) {
  if (book.author.empty()) return book.title;
  if (book.title.empty()) return book.author;
  if (format == OpdsFilenameFormat::TITLE_AUTHOR) return book.title + " - " + book.author;
  return book.author + " - " + book.title;
}

inline bool isStorytellerEbook(const OpdsEntry& entry) {
  char uuid[40];
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN];
  return StorytellerSync::parseDownloadLink(entry.href, uuid, format) && std::strcmp(format, "ebook") == 0;
}

// Storyteller lists each copy of a book (read-aloud, ebook) as its own entry
// with the same id, so a page of 50 books can hold more than 50 entries. Fold
// the copies into one row and download the plain ebook when there is one.
inline bool preferStorytellerEbook(const OpdsEntry& kept, const OpdsEntry& next) {
  return !isStorytellerEbook(kept) && isStorytellerEbook(next);
}
// Storyteller menu rows that are not plain catalog links.
inline constexpr char STORYTELLER_SEARCH_HREF[] = "crossink:storyteller-search";
inline constexpr char STORYTELLER_READING_HREF[] = "crossink:storyteller-reading";
inline constexpr char DOWNLOAD_ALL_HREF[] = "crossink:download-all";
inline constexpr char DELETE_DOWNLOADED_HREF[] = "crossink:delete-downloaded";
inline constexpr char QUEUE_HREF[] = "crossink:download-queue";
// Download all follows next-page links to the end of the catalog. These only
// stop a runaway feed: the queue counts books in 16 bits, and 5000 pages is
// 250,000 books at Storyteller's default 50 a page.
inline constexpr int DOWNLOAD_ALL_MAX_PAGES = 5000;
inline constexpr size_t DOWNLOAD_ALL_MAX_QUEUED = 60000;

inline bool isStorytellerEbookLink(const std::string& href) { return href.find("format=ebook") != std::string::npos; }
// Storyteller's built-in status (STATUS_READING in its web app); it sets a
// book to this status when progress is first uploaded.
inline constexpr char STORYTELLER_READING_STATUS[] = "Reading";

// Storyteller books go to <folder>/<letter>/, so no folder holds a whole
// library: FAT finds a name by reading its folder from the start. The letter
// is the file name's first (the author's, by default): A-Z, accented Latin
// letters under their base letter, digits under "0-9", the rest under "#".
inline const char* storytellerShard(const std::string& filename) {
  static const char* const LETTERS[] = {"A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M",
                                        "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z"};
  // U+00C0..U+00FF (UTF-8 C3 80..C3 BF) to a base letter, 0 for none.
  static const char LATIN1[] = "AAAAAAACEEEEIIIIDNOOOOO\0OUUUUYTSaaaaaaaceeeeiiiidnooooo\0ouuuuyty";
  if (filename.empty()) return "#";
  unsigned char c = static_cast<unsigned char>(filename[0]);
  if (c == 0xC3 && filename.size() > 1) {
    const unsigned char next = static_cast<unsigned char>(filename[1]);
    if (next >= 0x80 && next <= 0xBF) c = static_cast<unsigned char>(LATIN1[next - 0x80]);
  }
  if (c >= 'a' && c <= 'z') c = static_cast<unsigned char>(c - 'a' + 'A');
  if (c >= 'A' && c <= 'Z') return LETTERS[c - 'A'];
  if (c >= '0' && c <= '9') return "0-9";
  return "#";
}

inline uint32_t queuedPathKey(const char* path, const size_t length) {
  uint32_t hash = 2166136261u;  // FNV-1a
  for (size_t i = 0; i < length; ++i) hash = (hash ^ static_cast<uint8_t>(path[i])) * 16777619u;
  return hash;
}

// FAT matches names regardless of ASCII case, so names and paths are compared
// case-folded: "x.epub" and "X.epub" are the same file on the card.
inline uint32_t foldedKey(const char* text, const size_t length) {
  uint32_t hash = 2166136261u;  // FNV-1a
  for (size_t i = 0; i < length; ++i) {
    char c = text[i];
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    hash = (hash ^ static_cast<uint8_t>(c)) * 16777619u;
  }
  return hash;
}
inline uint32_t foldedKey(const std::string& text) { return foldedKey(text.c_str(), text.size()); }

inline const char* baseName(const std::string& path) {
  const size_t slash = path.rfind('/');
  return path.c_str() + (slash == std::string::npos ? 0 : slash + 1);
}

// Grows `keys` by one slot when the heap allows: std::vector aborts when
// growth fails, so check the largest free block first. Doubling keeps the
// number of reallocations (and fragments) small.
template <typename T>
inline bool reserveOneMore(std::vector<T>& keys) {
  if (keys.size() < keys.capacity()) return true;
  const size_t next = keys.capacity() < 256 ? 256 : keys.capacity() * 2;
  if (ESP.getMaxAllocHeap() < next * sizeof(T) + 4096) return false;
  keys.reserve(next);
  return true;
}

inline uint32_t mappedBookKey(const char* uuid, const char* format);

// Which book a download link names: its Storyteller id and format (the same
// book under any feed URL), or for another catalog the resolved URL itself.
inline uint32_t bookKeyForUrl(const std::string_view url) {
  char uuid[40];
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN];
  if (StorytellerSync::parseDownloadLink(url, uuid, format)) return mappedBookKey(uuid, format);
  return queuedPathKey(url.data(), url.size());
}

// " [1a2b3c4d]" before ".epub": the first digits of the Storyteller id, so the
// second book with a name always gets the same one.
inline void addBookTag(const std::string& url, std::string& path) {
  char uuid[40];
  char format[StorytellerSync::DOWNLOAD_FORMAT_LEN];
  char tag[16];
  if (StorytellerSync::parseDownloadLink(url, uuid, format)) {
    snprintf(tag, sizeof(tag), " [%.8s]", uuid);
  } else {
    snprintf(tag, sizeof(tag), " [%08lx]", static_cast<unsigned long>(queuedPathKey(url.c_str(), url.size())));
  }
  const size_t dot = path.rfind('.');
  path.insert(dot == std::string::npos || dot < path.rfind('/') + 1 ? path.size() : dot, tag);
}

inline uint32_t mappedBookKey(const char* uuid, const char* format) {
  uint32_t hash = 2166136261u;
  auto mix = [&hash](const char* text) {
    for (; *text; ++text) {
      hash ^= static_cast<uint8_t>(*text);
      hash *= 16777619u;
    }
  };
  mix(uuid);
  mix("\t");
  mix(format);
  return hash;
}
}  // namespace opds_storyteller

using namespace opds_storyteller;  // NOLINT: private header for the two browser files
