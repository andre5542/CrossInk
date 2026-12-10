#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

// Helpers that turn a catalog description (which servers often fill with HTML)
// into plain text for the book detail page. Both work in place and only ever
// shrink the text, so they need no allocation.
namespace OpdsDescriptionText {

// True when `c` after a '<' means the '<' opens a tag, comment or closing tag
// rather than being a literal less-than sign in plain text.
inline bool startsTag(const char next) {
  return (next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z') || next == '/' || next == '!' || next == '?';
}

// Append the UTF-8 form of a code point; returns bytes written (0 if invalid).
inline size_t appendCodePoint(char* out, const uint32_t cp) {
  if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
  if (cp < 0x80) {
    out[0] = static_cast<char>(cp);
    return 1;
  }
  if (cp < 0x800) {
    out[0] = static_cast<char>(0xC0 | (cp >> 6));
    out[1] = static_cast<char>(0x80 | (cp & 0x3F));
    return 2;
  }
  if (cp < 0x10000) {
    out[0] = static_cast<char>(0xE0 | (cp >> 12));
    out[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out[2] = static_cast<char>(0x80 | (cp & 0x3F));
    return 3;
  }
  out[0] = static_cast<char>(0xF0 | (cp >> 18));
  out[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
  out[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
  out[3] = static_cast<char>(0x80 | (cp & 0x3F));
  return 4;
}

// Replace the common HTML entities (&amp; &lt; &gt; &quot; &apos; &nbsp; and
// numeric &#N; / &#xH;) with their characters. Unknown entities stay as typed.
inline void decodeEntitiesInPlace(char* text) {
  char* write = text;
  for (const char* read = text; *read;) {
    if (*read != '&') {
      *write++ = *read++;
      continue;
    }
    const char* semi = strchr(read, ';');
    const size_t len = semi ? static_cast<size_t>(semi - read) : 0;
    char decoded[4];
    size_t decodedLen = 0;
    if (semi && len >= 3 && len <= 10) {
      if (!strncmp(read, "&amp;", 5)) {
        decoded[0] = '&';
        decodedLen = 1;
      } else if (!strncmp(read, "&lt;", 4)) {
        decoded[0] = '<';
        decodedLen = 1;
      } else if (!strncmp(read, "&gt;", 4)) {
        decoded[0] = '>';
        decodedLen = 1;
      } else if (!strncmp(read, "&quot;", 6)) {
        decoded[0] = '"';
        decodedLen = 1;
      } else if (!strncmp(read, "&apos;", 6)) {
        decoded[0] = '\'';
        decodedLen = 1;
      } else if (!strncmp(read, "&nbsp;", 6)) {
        decoded[0] = ' ';
        decodedLen = 1;
      } else if (read[1] == '#') {
        const bool hex = read[2] == 'x' || read[2] == 'X';
        char* end = nullptr;
        const unsigned long cp = strtoul(read + (hex ? 3 : 2), &end, hex ? 16 : 10);
        if (end == semi && semi > read + (hex ? 3 : 2))
          decodedLen = appendCodePoint(decoded, static_cast<uint32_t>(cp));
      }
    }
    if (decodedLen) {
      memcpy(write, decoded, decodedLen);
      write += decodedLen;
      read = semi + 1;
    } else {
      *write++ = *read++;
    }
  }
  *write = '\0';
}

// Remove every tag (and comment) from `text`, putting one space where a tag was
// so "one<br>two" does not run together, then collapse runs of whitespace.
// A '<' that does not open a tag (for example "a < b") is kept.
inline void stripTagsInPlace(char* text) {
  char* write = text;
  bool lastSpace = true;  // drop leading whitespace
  for (const char* read = text; *read;) {
    if (*read == '<' && startsTag(read[1])) {
      const char* close = strchr(read, '>');
      if (!close) break;  // unterminated tag: drop the rest
      read = close + 1;
      if (!lastSpace) {
        *write++ = ' ';
        lastSpace = true;
      }
      continue;
    }
    const bool space = *read == ' ' || *read == '\n' || *read == '\r' || *read == '\t';
    if (space) {
      if (!lastSpace) *write++ = ' ';
      lastSpace = true;
    } else {
      *write++ = *read;
      lastSpace = false;
    }
    ++read;
  }
  while (write > text && write[-1] == ' ') --write;
  *write = '\0';
}

// Entities first so escaped markup ("&lt;p&gt;") is stripped too, then tags.
inline void toPlainText(char* text) {
  decodeEntitiesInPlace(text);
  stripTagsInPlace(text);
}

}  // namespace OpdsDescriptionText
