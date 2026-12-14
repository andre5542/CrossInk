#pragma once

#include <ArduinoJson.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

/**
 * A few facts about one Storyteller book for its description page, read from
 * the book's own record (GET /api/v2/books/<uuid>): the list feed carries only
 * the title, author and summary.
 *
 * The record can be tens of KB (it holds the ebook's manifest), so it is
 * streamed to the SD card and read back through a filter that keeps only the
 * fields below; what stays in RAM is this fixed struct, about 300 bytes, while
 * the page is open.
 */
namespace StorytellerBookInfo {

struct Info {
  uint32_t fileSizeBytes = 0;  // the plain ebook a download gets; 0 when unknown or none
  uint16_t pageCount = 0;
  uint16_t year = 0;
  int8_t percent = -1;        // reading position, -1 when none is saved
  char status[24] = {};       // "To read", "Reading", "Read" or the server's own label
  char series[64] = {};       // "Name #2", the featured series first
  char collections[96] = {};  // "A, B, C", cut to fit
  char language[12] = {};
  char tags[80] = {};
};

// Extracts the book uuid from an OPDS entry id ("urn:uuid:<uuid>"); false when
// the id is not one. `out` receives 36 characters and a terminator.
bool uuidFromEntryId(std::string_view id, char (&out)[37]);

// The fields fill() reads, as an ArduinoJson filter.
void buildFilter(JsonDocument& filter);

// Reads a (filtered) book record into `out`. Missing fields stay empty.
void fill(JsonVariantConst book, Info& out);

// True when nothing worth a line was found.
bool empty(const Info& info);

}  // namespace StorytellerBookInfo
