#include "StorytellerBookInfo.h"

#include <cmath>
#include <cstring>

namespace StorytellerBookInfo {
namespace {

// Appends `text` to the C string in `out` (capacity `size`), cutting at a
// character boundary so a UTF-8 sequence is never split. Returns false once
// the buffer is full.
bool append(char* out, const size_t size, const char* text) {
  size_t used = std::strlen(out);
  if (used + 1 >= size) return false;
  size_t room = size - 1 - used;
  size_t length = std::strlen(text);
  const bool fits = length <= room;
  if (!fits) {
    length = room;
    // Step back over continuation bytes to the start of the cut character.
    while (length > 0 && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80) --length;
  }
  std::memcpy(out + used, text, length);
  out[used + length] = '\0';
  return fits;
}

// Joins the "name" of each array element with ", ".
void joinNames(JsonArrayConst items, char* out, const size_t size) {
  out[0] = '\0';
  for (JsonObjectConst item : items) {
    const char* name = item["name"] | "";
    if (!*name) continue;
    if (out[0] && !append(out, size, ", ")) return;
    if (!append(out, size, name)) return;
  }
}

void copy(char* out, const size_t size, const char* text) {
  out[0] = '\0';
  append(out, size, text);
}

}  // namespace

bool uuidFromEntryId(const std::string_view id, char (&out)[37]) {
  constexpr std::string_view PREFIX = "urn:uuid:";
  if (id.size() != PREFIX.size() + 36 || id.substr(0, PREFIX.size()) != PREFIX) return false;
  const std::string_view uuid = id.substr(PREFIX.size());
  for (size_t i = 0; i < uuid.size(); ++i) {
    const char c = uuid[i];
    const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    if (dash ? c != '-' : !hex) return false;
  }
  std::memcpy(out, uuid.data(), uuid.size());
  out[36] = '\0';
  return true;
}

void buildFilter(JsonDocument& filter) {
  filter["language"] = true;
  filter["publicationDate"] = true;
  filter["pageCount"] = true;
  filter["series"][0]["name"] = true;
  filter["series"][0]["position"] = true;
  filter["collections"][0]["name"] = true;
  filter["tags"][0]["name"] = true;
  filter["status"]["label"] = true;
  filter["status"]["name"] = true;
  filter["position"]["locator"]["locations"]["totalProgression"] = true;
  filter["ebook"]["fileSize"] = true;
  filter["ebook"]["pageCount"] = true;
}

void fill(const JsonVariantConst book, Info& out) {
  out = Info{};
  // The reader downloads the plain ebook only, so that is the size that matters.
  const JsonVariantConst ebook = book["ebook"];
  if (!ebook.isNull()) {
    const double size = ebook["fileSize"] | 0.0;
    if (size > 0 && size < 4294967295.0) out.fileSizeBytes = static_cast<uint32_t>(size);
  }
  const int pages = ebook["pageCount"] | (book["pageCount"] | 0);
  if (pages > 0 && pages < 65536) out.pageCount = static_cast<uint16_t>(pages);

  const char* date = book["publicationDate"] | "";
  if (std::strlen(date) >= 4) {
    int year = 0;
    for (int i = 0; i < 4 && year >= 0; ++i) year = date[i] >= '0' && date[i] <= '9' ? year * 10 + date[i] - '0' : -1;
    if (year > 0) out.year = static_cast<uint16_t>(year);
  }
  copy(out.language, sizeof(out.language), book["language"] | "");

  const JsonVariantConst status = book["status"];
  const char* label = status["label"] | "";
  copy(out.status, sizeof(out.status), *label ? label : (status["name"] | ""));
  const JsonVariantConst progression = book["position"]["locator"]["locations"]["totalProgression"];
  if (progression.is<double>()) {
    const double value = progression.as<double>();
    if (value >= 0 && value <= 1) out.percent = static_cast<int8_t>(std::lround(value * 100));
  }

  JsonArrayConst series = book["series"];
  if (series.size() > 0) {
    const JsonObjectConst first = series[0];
    copy(out.series, sizeof(out.series), first["name"] | "");
    const JsonVariantConst position = first["position"];
    if (out.series[0] && position.is<double>() && position.as<double>() > 0) {
      char number[16];
      const double value = position.as<double>();
      if (value == std::floor(value)) {
        snprintf(number, sizeof(number), " #%ld", static_cast<long>(value));
      } else {
        snprintf(number, sizeof(number), " #%g", value);
      }
      append(out.series, sizeof(out.series), number);
    }
  }
  joinNames(book["collections"], out.collections, sizeof(out.collections));
  joinNames(book["tags"], out.tags, sizeof(out.tags));
}

bool empty(const Info& info) {
  return !info.fileSizeBytes && !info.pageCount && !info.year && info.percent < 0 && !info.status[0] &&
         !info.series[0] && !info.collections[0] && !info.language[0] && !info.tags[0];
}

}  // namespace StorytellerBookInfo
