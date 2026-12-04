#pragma once

#include <cstdint>

#include "HalStorage.h"
namespace FsHelpers {
inline bool directoryIterationFailed(HalFile& file) { return file.allocationFailed() || file.iterationFailed(); }
inline bool resolveRootDirectoryIgnoreCase(const char* path, char* out, size_t length) {
  if (!Storage.exists(path)) return false;
  std::snprintf(out, length, "%s", path);
  return true;
}
// Several names at once, as FsHelpers::resolveRootDirectoriesIgnoreCase.
constexpr size_t MAX_ROOT_LOOKUPS = 8;
inline uint8_t resolveRootDirectoriesIgnoreCase(const char* const* paths, size_t count, char* const* out, size_t length,
                                                bool* failed = nullptr) {
  if (failed) *failed = false;
  uint8_t found = 0;
  for (size_t i = 0; i < count && i < MAX_ROOT_LOOKUPS; ++i) {
    if (resolveRootDirectoryIgnoreCase(paths[i], out[i], length)) found |= static_cast<uint8_t>(1u << i);
  }
  return found;
}
}  // namespace FsHelpers
