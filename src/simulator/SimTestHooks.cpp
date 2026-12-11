// Simulator-only test hooks for tools/regression/ (see SimTestHooks.h).
//
// Nothing here allocates: the simulator routes firmware malloc/new into the
// X3/X4 heap model (scripts/simulator_device_limits.py), and test plumbing
// must not change the heap figures the suite checks. Buffers are static.

#if defined(SIMULATOR)

#include "SimTestHooks.h"

#include <dirent.h>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace {

bool envOn(const char* name) {
  const char* value = std::getenv(name);
  return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
}

// --- Screen text -----------------------------------------------------------

constexpr size_t kScreenTextBytes = 16384;
std::mutex screenMutex;
char screenText[kScreenTextBytes];
size_t screenTextLength = 0;
char lastPrinted[kScreenTextBytes];

bool screenTextEnabled() {
  static const bool enabled = envOn("CROSSINK_SIM_SCREEN_TEXT");
  return enabled;
}

void appendScreenText(const char* text) {
  if (screenTextLength > 0 && screenTextLength + 3 < kScreenTextBytes) {
    std::memcpy(screenText + screenTextLength, " | ", 3);
    screenTextLength += 3;
  }
  for (const char* p = text; *p != '\0' && screenTextLength + 1 < kScreenTextBytes; ++p) {
    // One serial line per screen: fold control characters.
    screenText[screenTextLength++] = (*p == '\n' || *p == '\r' || *p == '\t') ? ' ' : *p;
  }
  screenText[screenTextLength] = '\0';
}

// --- Last shown frame ------------------------------------------------------

constexpr size_t kFrameBytes = 131072;  // largest panel: 1216x684 1bpp
std::mutex frameMutex;
uint8_t frame[kFrameBytes];
uint16_t frameWidth = 0;
uint16_t frameHeight = 0;
int frameOrientation = 0;

// --- Control directory -----------------------------------------------------

const char* controlDir() {
  static const char* dir = std::getenv("CROSSINK_SIM_CONTROL");
  return (dir != nullptr && dir[0] != '\0') ? dir : nullptr;
}

// --- Crash trace -----------------------------------------------------------

void crashHandler(int sig) {
  // Only async-signal-safe calls: write() and backtrace_symbols_fd().
  char header[96];
  const int n = snprintf(header, sizeof(header), "\n[CRASH] signal %d (%s); backtrace:\n", sig,
                         sig == SIGSEGV   ? "SIGSEGV"
                         : sig == SIGABRT ? "SIGABRT"
                         : sig == SIGBUS  ? "SIGBUS"
                         : sig == SIGFPE  ? "SIGFPE"
                                          : "?");
  if (n > 0) (void)!write(STDOUT_FILENO, header, static_cast<size_t>(n));
  void* frames[64];
  const int depth = backtrace(frames, 64);
  backtrace_symbols_fd(frames, depth, STDOUT_FILENO);
  static const char footer[] = "[CRASH] end of backtrace\n";
  (void)!write(STDOUT_FILENO, footer, sizeof(footer) - 1);
  signal(sig, SIG_DFL);
  raise(sig);
}

__attribute__((constructor)) void installCrashTrace() {
  if (!envOn("CROSSINK_SIM_CRASH_TRACE")) return;
  // Load libgcc's unwinder now: backtrace() would otherwise load it lazily
  // (with malloc) from inside the signal handler.
  void* warm[2];
  backtrace(warm, 2);
  for (int sig : {SIGSEGV, SIGABRT, SIGBUS, SIGFPE}) signal(sig, crashHandler);
}

}  // namespace

void simTestScreenText(const char* text) {
  if (!screenTextEnabled() || text == nullptr || text[0] == '\0') return;
  std::lock_guard<std::mutex> lock(screenMutex);
  appendScreenText(text);
}

void simTestScreenCleared() {
  if (!screenTextEnabled()) return;
  std::lock_guard<std::mutex> lock(screenMutex);
  screenTextLength = 0;
  screenText[0] = '\0';
}

void simTestFrameShown(const uint8_t* buffer, uint16_t panelWidth, uint16_t panelHeight, int orientation) {
  if (screenTextEnabled()) {
    std::lock_guard<std::mutex> lock(screenMutex);
    if (std::strcmp(screenText, lastPrinted) != 0) {
      std::memcpy(lastPrinted, screenText, screenTextLength + 1);
      std::printf("[SCREEN] %s\n", screenText);
      std::fflush(stdout);
    }
  }
  if (controlDir() == nullptr || buffer == nullptr) return;
  const size_t bytes = static_cast<size_t>(panelWidth) * panelHeight / 8;
  if (bytes > kFrameBytes) return;
  std::lock_guard<std::mutex> lock(frameMutex);
  std::memcpy(frame, buffer, bytes);
  frameWidth = panelWidth;
  frameHeight = panelHeight;
  frameOrientation = orientation;
}

extern "C" bool simTestNextCommand(char* buf, size_t size) {
  const char* dir = controlDir();
  if (dir == nullptr || buf == nullptr || size == 0) return false;

  // The input pump runs every few milliseconds; look at the folder at most
  // every 20 ms.
  static auto lastScan = std::chrono::steady_clock::time_point{};
  const auto now = std::chrono::steady_clock::now();
  if (now - lastScan < std::chrono::milliseconds(20)) return false;
  lastScan = now;

  DIR* d = opendir(dir);
  if (d == nullptr) return false;
  char oldest[256] = {0};
  while (const dirent* entry = readdir(d)) {
    const size_t len = std::strlen(entry->d_name);
    if (len < 5 || len >= sizeof(oldest) || std::strcmp(entry->d_name + len - 4, ".cmd") != 0) continue;
    if (oldest[0] == '\0' || std::strcmp(entry->d_name, oldest) < 0) std::memcpy(oldest, entry->d_name, len + 1);
  }
  closedir(d);
  if (oldest[0] == '\0') return false;

  char path[512];
  snprintf(path, sizeof(path), "%s/%s", dir, oldest);
  const int fd = open(path, O_RDONLY);
  if (fd < 0) return false;
  const ssize_t n = read(fd, buf, size - 1);
  close(fd);
  unlink(path);
  size_t len = n > 0 ? static_cast<size_t>(n) : 0;
  while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' ')) --len;
  buf[len] = '\0';
  return len > 0;
}

extern "C" void simTestWriteShot(const char* path) {
  if (path == nullptr || path[0] == '\0') return;
  std::lock_guard<std::mutex> lock(frameMutex);
  FILE* f = std::fopen(path, "wb");
  if (f == nullptr) {
    std::printf("[SIMTEST] cannot write screenshot %s\n", path);
    return;
  }
  // Panel-native 1bpp frame as an 8-bit PGM; the orientation comment lets the
  // runner rotate it to what the reader shows.
  std::fprintf(f, "P5\n# orientation %d\n%u %u\n255\n", frameOrientation, frameWidth, frameHeight);
  const size_t bytes = static_cast<size_t>(frameWidth) * frameHeight / 8;
  for (size_t i = 0; i < bytes; ++i) {
    unsigned char px[8];
    for (int bit = 0; bit < 8; ++bit) px[bit] = (frame[i] & (0x80 >> bit)) ? 255 : 0;
    std::fwrite(px, 1, 8, f);
  }
  std::fclose(f);
  std::printf("[SIMTEST] shot %s\n", path);
  std::fflush(stdout);
}

#endif
