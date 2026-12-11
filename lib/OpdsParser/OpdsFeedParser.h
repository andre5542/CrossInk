#pragma once

#include <Memory.h>

#include <memory>

#include "OpdsJsonParser.h"

// Sniff the response, then allocate only the selected parser. Both formats
// write into the browser's existing bounded, fallibly allocated entry array.
class OpdsFeedParser final : public Print {
 public:
  OpdsFeedParser(OpdsEntry* entries, size_t capacity) : entries(entries), capacity(capacity) {}
  size_t write(uint8_t byte) override { return write(&byte, 1); }
  size_t write(const uint8_t* bytes, size_t length) override;
  void flush() override;
  explicit operator bool() const { return getErrorReason() == OpdsParserError::NONE; }
  OpdsParserError getErrorReason() const;
  size_t getEntryCount() const { return xml ? xml->getEntryCount() : json ? json->getEntryCount() : 0; }
  bool wasTruncated() const { return xml ? xml->wasTruncated() : json && json->truncated(); }
  // Items in the whole list across all pages, or -1 when the feed does not say.
  int32_t getTotalResults() const { return xml ? xml->getTotalResults() : json ? json->totalItems() : -1; }
  // The server's page size, or -1 when the feed does not say.
  int32_t getItemsPerPage() const { return xml ? xml->getItemsPerPage() : json ? json->itemsPerPage() : -1; }
  const std::string& getSearchDescriptionUrl() const;
  const std::string& getSearchTemplate() const;
  const std::string& getNextPageUrl() const;
  const std::string& getPrevPageUrl() const;
  void setPreferredLanguage(const char* language);
  // OPDS 1 (Atom) feeds only; see OpdsCopyPreference.
  void setMergeCopies(OpdsCopyPreference prefer) { mergeCopies = prefer; }
  // OPDS 1 (Atom) feeds only; see OpdsParser::setSkipEntries.
  void setSkipEntries(size_t count) { skipEntries = count; }
  // An Atom feed whose entry buffer is full: the rest of the response cannot
  // be shown, so the caller can stop downloading it (a server that does not
  // page can send thousands of entries, megabytes the reader would only
  // download and parse to throw away). Its later entries are reached with
  // setSkipEntries on a new request.
  bool full() const { return xml && xml->wasTruncated(); }

 private:
  OpdsEntry* entries;
  size_t capacity;
  std::unique_ptr<OpdsParser> xml;
  std::unique_ptr<OpdsJsonParser> json;
  OpdsParserError failure = OpdsParserError::NONE;
  uint8_t bomBytes = 0;
  char language[12] = {};
  OpdsCopyPreference mergeCopies = nullptr;
  size_t skipEntries = 0;
};
