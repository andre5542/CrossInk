#include "storyteller/StorytellerClippingIds.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace StorytellerClippings {
bool uuidFromSyncId(const std::string_view id, char (&uuid)[37]) {
  char hex[33];
  if (id.size() == 32) {
    memcpy(hex, id.data(), 32);
  } else if (id.size() == 16) {
    // Ids saved before they were random: pad, so the way back is exact.
    memset(hex, '0', 16);
    memcpy(hex + 16, id.data(), 16);
  } else {
    return false;
  }
  hex[32] = '\0';
  for (size_t i = 0; i < 32; ++i) {
    const char c = hex[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  snprintf(uuid, sizeof(uuid), "%.8s-%.4s-%.4s-%.4s-%.12s", hex, hex + 8, hex + 12, hex + 16, hex + 20);
  return true;
}

bool syncIdFromUuid(const std::string_view uuid, std::string& id) {
  id.clear();
  if (uuid.size() != 36) return false;
  for (size_t i = 0; i < uuid.size(); ++i) {
    const char c = uuid[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != '-') return false;
      continue;
    }
    if (c >= '0' && c <= '9')
      id.push_back(c);
    else if (c >= 'a' && c <= 'f')
      id.push_back(c);
    else if (c >= 'A' && c <= 'F')
      id.push_back(static_cast<char>(c - 'A' + 'a'));
    else
      return false;
  }
  if (id.compare(0, 16, "0000000000000000") == 0) id.erase(0, 16);
  return true;
}

int spineIndexFromReference(const std::string_view reference) {
  if (reference.find("crengine(") == std::string_view::npos) return -1;
  constexpr std::string_view FRAGMENT = "DocFragment[";
  const size_t at = reference.find(FRAGMENT);
  if (at == std::string_view::npos) return -1;
  size_t i = at + FRAGMENT.size();
  long value = 0;
  size_t digits = 0;
  while (i < reference.size() && reference[i] >= '0' && reference[i] <= '9' && digits < 6) {
    value = value * 10 + (reference[i] - '0');
    ++i;
    ++digits;
  }
  if (!digits || i >= reference.size() || reference[i] != ']' || value < 1 || value > UINT16_MAX) return -1;
  return static_cast<int>(value - 1);
}
}  // namespace StorytellerClippings
