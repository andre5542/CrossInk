#ifdef SIMULATOR
// Simulator model of the X3/X4 (ESP32-C3) heap, Wi-Fi/TLS/task heap costs and
// Wi-Fi/SD speed. See DeviceLimits.h and docs/simulator-device-limits.md.
//
// How the heap model works, in Node terms: the firmware's malloc/new are
// redirected (linker --wrap plus replacement operator new) into a fixed-size
// "fake device RAM" buffer managed by TLSF, the same allocator ESP-IDF uses.
// When that buffer is full or too fragmented, malloc returns NULL and a
// throwing `new` aborts, exactly as on the device. The simulator library's own
// host-side buffers (SDL screenshots, log capture, HTTP shims) are redirected
// back to the host allocator at link time, so only firmware memory counts.

#include "DeviceLimits.h"

#include <execinfo.h>
#include <malloc.h>
#include <pthread.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <thread>

#include "tlsf/tlsf.h"

extern "C" {
void* __real_malloc(size_t size);
void __real_free(void* ptr);
void* __real_calloc(size_t count, size_t size);
void* __real_realloc(void* ptr, size_t size);
int __real_posix_memalign(void** out, size_t align, size_t size);
void* __real_aligned_alloc(size_t align, size_t size);
void* __real_memalign(size_t align, size_t size);
}

namespace {

// ---------------------------------------------------------------------------
// Profile. Defaults are the Xteink X3/X4 (ESP32-C3, no PSRAM) figures; the
// sources of each number are in docs/simulator-device-limits.md.
// ---------------------------------------------------------------------------
struct Profile {
  bool enabled;
  uint32_t mainRegion;        // contiguous main DRAM heap region
  uint32_t secondRegion;      // ROM startup-stack region ESP-IDF adds to the heap after boot
  uint32_t reserve;           // heap the device's IDF/Arduino/drivers use that the simulator does not allocate
  uint32_t wifiHeap;          // Wi-Fi driver + lwIP buffers while the radio is on
  uint32_t wifiMaxAlloc;      // largest allocatable block while Wi-Fi is on
  uint32_t tlsHeap;           // one wolfSSL session after the handshake
  uint32_t tlsHandshakeHeap;  // extra transient heap during the handshake
  uint32_t mbedHeap;          // one mbedTLS session (ESP HTTP client / OTA)
  uint32_t mbedHandshakeHeap;
  uint32_t taskOverhead;    // FreeRTOS TCB per task
  uint32_t netKBps;         // plain HTTP throughput
  uint32_t tlsKBps;         // HTTPS throughput (wolfSSL decrypt on a 160 MHz RISC-V core)
  uint32_t netLatencyMs;    // per TCP connect
  uint32_t tlsHandshakeMs;  // extra per TLS handshake
  uint32_t sdReadKBps;
  uint32_t sdWriteKBps;
};

constexpr size_t ARENA_BYTES = 1024 * 1024;  // upper bound for both regions
alignas(16) unsigned char g_arena[ARENA_BYTES];
alignas(16) unsigned char g_control[16 * 1024];

pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_once_t g_once = PTHREAD_ONCE_INIT;
Profile g_profile{};
tlsf_t g_tlsf = nullptr;
pool_t g_pools[2] = {nullptr, nullptr};
size_t g_initialFree = 0;
size_t g_used = 0;
size_t g_minFree = 0;
// Host bytes per device byte. On a 64-bit PC, pointers, std::string,
// std::vector and std::function are twice their C3 size, so the same firmware
// structures take more memory there. The heap model is sized in host bytes
// (device figure x scale) and reports device bytes (host figure / scale).
// 32-bit builds use 1.0 and match the device's layout.
double g_scale = 1.0;
inline size_t toHost(size_t deviceBytes) { return static_cast<size_t>(deviceBytes * g_scale + 0.5); }
inline size_t toDevice(size_t hostBytes) { return static_cast<size_t>(hostBytes / g_scale); }
size_t g_largestCache = 0;
bool g_largestDirty = true;
bool g_wifiOn = false;
void* g_reserveBlock = nullptr;

constexpr int WIFI_CHUNKS = 8;
void* g_wifiBlocks[WIFI_CHUNKS] = {};

constexpr int TLS_SLOTS = 8;
constexpr int TLS_SESSION_CHUNKS = 3;
constexpr int TLS_HANDSHAKE_CHUNKS = 3;
static_assert(TLS_SESSION_CHUNKS == 3 && TLS_HANDSHAKE_CHUNKS == 3, "release loops assume 3 chunks");
struct TlsSlot {
  const void* owner;
  void* session[TLS_SESSION_CHUNKS];
  void* handshake[TLS_HANDSHAKE_CHUNKS];
};
TlsSlot g_tls[TLS_SLOTS] = {};

constexpr int TASK_SLOTS = 64;
struct TaskSlot {
  void* task;
  void* stack;
};
TaskSlot g_tasks[TASK_SLOTS] = {};
thread_local int t_staticTaskCreate = 0;
thread_local int t_hostHeapDepth = 0;

// --- configuration --------------------------------------------------------

const char* profileFileValue(const char* key) {
  // Optional KEY=VALUE file written by tools/device-rig/calibrate_heap.py.
  static char buffer[4096];
  static bool loaded = false;
  if (!loaded) {
    loaded = true;
    buffer[0] = '\0';
    const char* path = std::getenv("CROSSPOINT_SIM_DEVICE_PROFILE");
    if (path && *path) {
      if (FILE* f = std::fopen(path, "r")) {
        const size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, f);
        buffer[n] = '\0';
        std::fclose(f);
      } else {
        std::fprintf(stderr, "[SIMHEAP] cannot read CROSSPOINT_SIM_DEVICE_PROFILE=%s\n", path);
      }
    }
  }
  const size_t keyLen = std::strlen(key);
  for (const char* line = buffer; *line;) {
    while (*line == ' ' || *line == '\t') ++line;
    if (std::strncmp(line, key, keyLen) == 0 && line[keyLen] == '=') return line + keyLen + 1;
    const char* next = std::strchr(line, '\n');
    if (!next) break;
    line = next + 1;
  }
  return nullptr;
}

uint32_t setting(const char* key, uint32_t fallback) {
  const char* value = std::getenv(key);
  if (!value || !*value) value = profileFileValue(key);
  if (!value || !*value) return fallback;
  char* end = nullptr;
  errno = 0;
  const unsigned long parsed = std::strtoul(value, &end, 10);
  if (errno == ERANGE || end == value || (*end && *end != '\n' && *end != '\r' && *end != ' ')) {
    std::fprintf(stderr, "[SIMHEAP] ignoring %s=%s (not a number)\n", key, value);
    return fallback;
  }
  return static_cast<uint32_t>(parsed);
}

bool limitsRequested() {
  const char* value = std::getenv("CROSSPOINT_SIM_DEVICE_LIMITS");
  if (value && *value) return !(std::strcmp(value, "0") == 0 || std::strcmp(value, "off") == 0);
#if defined(BOARD_HAS_PSRAM)
  return false;  // the model describes the C3 boards; S3 profiles opt in explicitly
#else
  return true;
#endif
}

size_t sumFree(pool_t pool, size_t* largest) {
  struct Acc {
    size_t free;
    size_t largest;
  } acc{0, 0};
  tlsf_walk_pool(
      pool,
      [](void*, size_t size, int used, void* user) {
        auto* a = static_cast<Acc*>(user);
        if (!used) {
          a->free += size;
          if (size > a->largest) a->largest = size;
        }
      },
      &acc);
  if (largest && acc.largest > *largest) *largest = acc.largest;
  return acc.free;
}

void initOnce() {
  Profile p{};
  p.enabled = limitsRequested();
  // See docs/simulator-device-limits.md for the derivation of these figures.
  p.mainRegion = setting("CROSSPOINT_SIM_HEAP_MAIN", 235952);
  p.secondRegion = setting("CROSSPOINT_SIM_HEAP_SECOND", 8192);
  p.reserve = setting("CROSSPOINT_SIM_HEAP_RESERVE", 83968);
  p.wifiHeap = setting("CROSSPOINT_SIM_WIFI_HEAP", 50 * 1024);
  p.wifiMaxAlloc = setting("CROSSPOINT_SIM_WIFI_MAX_ALLOC", 65524);
  p.tlsHeap = setting("CROSSPOINT_SIM_TLS_HEAP", 22 * 1024);
  p.tlsHandshakeHeap = setting("CROSSPOINT_SIM_TLS_HANDSHAKE_HEAP", 12 * 1024);
  p.mbedHeap = setting("CROSSPOINT_SIM_MBEDTLS_HEAP", 30 * 1024);
  p.mbedHandshakeHeap = setting("CROSSPOINT_SIM_MBEDTLS_HANDSHAKE_HEAP", 12 * 1024);
  p.taskOverhead = setting("CROSSPOINT_SIM_TASK_OVERHEAD", 352);
  p.netKBps = setting("CROSSPOINT_SIM_NET_KBPS", 600);
  p.tlsKBps = setting("CROSSPOINT_SIM_TLS_KBPS", 250);
  p.netLatencyMs = setting("CROSSPOINT_SIM_NET_LATENCY_MS", 30);
  p.tlsHandshakeMs = setting("CROSSPOINT_SIM_TLS_HANDSHAKE_MS", 700);
  p.sdReadKBps = setting("CROSSPOINT_SIM_SD_READ_KBPS", 1200);
  p.sdWriteKBps = setting("CROSSPOINT_SIM_SD_WRITE_KBPS", 400);

  const size_t overhead = tlsf_pool_overhead();
#if SIZE_MAX > UINT32_MAX
  // Measured: the settings screen takes 1.68x its 32-bit heap on x86-64, the
  // home screen 1.08x, byte buffers 1.0x. 1.35 keeps pointer-heavy screens
  // from failing falsely while large buffers stay close to their device cost.
  g_scale = setting("CROSSPOINT_SIM_HOST_SCALE_PERCENT", 135) / 100.0;
#else
  g_scale = setting("CROSSPOINT_SIM_HOST_SCALE_PERCENT", 100) / 100.0;
#endif
  if (g_scale < 1.0) g_scale = 1.0;
  if (toHost(p.mainRegion) + toHost(p.secondRegion) + 2 * overhead + 64 > ARENA_BYTES ||
      tlsf_size() > sizeof(g_control)) {
    std::fprintf(stderr, "[SIMHEAP] heap regions exceed the %zu-byte arena; device limits disabled\n", ARENA_BYTES);
    p.enabled = false;
  }
  g_profile = p;
  if (!p.enabled) {
    std::fprintf(stderr, "[SIMHEAP] device limits off (host heap, unthrottled I/O)\n");
    return;
  }

  g_tlsf = tlsf_create(g_control);
  // Two pools, as on the C3: a block can never span the gap between them.
  const size_t mainBytes = (toHost(p.mainRegion) + overhead + 7) & ~size_t{7};
  g_pools[0] = tlsf_add_pool(g_tlsf, g_arena, mainBytes);
  g_initialFree += sumFree(g_pools[0], nullptr);
  // The system reserve sits in the main region (allocated before the second
  // region exists), as the device's boot-time allocations do.
  if (p.reserve > 0) {
    g_reserveBlock = tlsf_malloc(g_tlsf, toHost(p.reserve));
    if (g_reserveBlock) g_used += tlsf_block_size(g_reserveBlock) + tlsf_alloc_overhead();
  }
  if (p.secondRegion > 0) {
    const size_t secondStart = (mainBytes + 64 + 15) & ~size_t{15};
    g_pools[1] = tlsf_add_pool(g_tlsf, g_arena + secondStart, (toHost(p.secondRegion) + overhead + 7) & ~size_t{7});
  }
  if (g_pools[1]) g_initialFree += sumFree(g_pools[1], nullptr);
  g_minFree = g_initialFree - g_used;
  std::fprintf(
      stderr,
      "[SIMHEAP] X3/X4 device limits on: heap %zu B (%u + %u B regions), %zu B free at start; "
      "Wi-Fi %u B, TLS %u+%u B, net %u/%u KB/s, SD %u/%u KB/s. CROSSPOINT_SIM_DEVICE_LIMITS=0 turns this off.\n",
      toDevice(g_initialFree), p.mainRegion, p.secondRegion, toDevice(g_minFree), p.wifiHeap, p.tlsHeap,
      p.tlsHandshakeHeap, p.netKBps, p.tlsKBps, p.sdReadKBps, p.sdWriteKBps);
  if (g_scale > 1.0)
    std::fprintf(stderr,
                 "[SIMHEAP] 64-bit host: %.2f host bytes count as one device byte (pointers are twice their C3 "
                 "size). A 32-bit simulator build (env simulator-c3) has the device's layout.\n",
                 g_scale);
}

inline void ensureInit() { pthread_once(&g_once, initOnce); }

inline bool inArena(const void* ptr) {
  return ptr >= static_cast<const void*>(g_arena) && ptr < static_cast<const void*>(g_arena + ARENA_BYTES);
}

struct Lock {
  Lock() { pthread_mutex_lock(&g_lock); }
  ~Lock() { pthread_mutex_unlock(&g_lock); }
};

// Host bytes.
size_t currentFreeLocked() { return g_initialFree - g_used; }

// ESP-IDF reports the largest block it can guarantee to allocate: TLSF rounds
// a request up to its size class, so heap_caps_get_largest_free_block()
// returns the block size rounded down to a class boundary, less the block
// header (X3/X4 logs show 65524, 102388, 114676 = 64, 100, 112 KiB - 12).
size_t fitSize(size_t block) {
  if (block < 256) return block;
  int fl = 0;
  for (size_t v = block; v > 1; v >>= 1) ++fl;
  const size_t step = size_t{1} << (fl - 5);
  const size_t rounded = block / step * step;
  return rounded > 12 ? rounded - 12 : 0;
}

size_t largestLocked() {
  if (g_largestDirty) {
    size_t largest = 0;
    for (pool_t pool : g_pools)
      if (pool) sumFree(pool, &largest);
    g_largestCache = largest;
    g_largestDirty = false;
  }
  size_t largest = g_largestCache;
  if (g_wifiOn && largest > toHost(g_profile.wifiMaxAlloc)) largest = toHost(g_profile.wifiMaxAlloc);
  return largest;  // host bytes; reported through fitSize(toDevice(...))
}

void noteAllocLocked(void* ptr) {
  g_used += tlsf_block_size(ptr) + tlsf_alloc_overhead();
  g_largestDirty = true;
  const size_t freeNow = currentFreeLocked();
  if (freeNow < g_minFree) {
    g_minFree = freeNow;
    // CROSSPOINT_SIM_HEAP_LOG=1 logs each new low-water mark (in 4 KB steps).
    static const bool logLows = [] {
      const char* v = std::getenv("CROSSPOINT_SIM_HEAP_LOG");
      return v && *v && *v != '0';
    }();
    static size_t lastLogged = SIZE_MAX;
    if (logLows && (lastLogged == SIZE_MAX || freeNow + 4096 <= lastLogged)) {
      lastLogged = freeNow;
      std::fprintf(stderr, "[SIMHEAP] low-water: free=%zu largest=%zu (device bytes)\n", toDevice(freeNow),
                   fitSize(toDevice(largestLocked())));
    }
  }
}

void noteFreeLocked(void* ptr) {
  g_used -= tlsf_block_size(ptr) + tlsf_alloc_overhead();
  g_largestDirty = true;
}

void reportFailureLocked(const char* what, size_t size) {
  std::fprintf(stderr, "[SIMHEAP] %s(%zu) failed: free=%zu largest=%zu%s (X3 heap limit, device bytes)\n", what, size,
               toDevice(currentFreeLocked()), fitSize(toDevice(largestLocked())), g_wifiOn ? " wifi=on" : "");
  // CROSSPOINT_SIM_HEAP_BACKTRACE=1 prints the failing call stack (resolve with addr2line).
  static const bool trace = [] {
    const char* v = std::getenv("CROSSPOINT_SIM_HEAP_BACKTRACE");
    return v && *v && *v != '0';
  }();
  if (trace) {
    void* frames[32];
    backtrace_symbols_fd(frames, backtrace(frames, 32), 2);
  }
}

void* arenaAllocLocked(size_t size, size_t align, const char* what) {
  if (size == 0) size = 1;
  if (g_wifiOn && size > toHost(g_profile.wifiMaxAlloc)) {
    reportFailureLocked(what, size);
    return nullptr;
  }
  void* ptr = align > 8 ? tlsf_memalign(g_tlsf, align, size) : tlsf_malloc(g_tlsf, size);
  if (!ptr) {
    reportFailureLocked(what, size);
    return nullptr;
  }
  noteAllocLocked(ptr);
  return ptr;
}

void* deviceAlloc(size_t size, size_t align, const char* what) {
  ensureInit();
  if (!g_profile.enabled || t_hostHeapDepth > 0) {
    if (align <= 16) return __real_malloc(size ? size : 1);
    void* out = nullptr;
    return __real_posix_memalign(&out, align, size ? size : 1) == 0 ? out : nullptr;
  }
  Lock lock;
  return arenaAllocLocked(size, align, what);
}

void deviceFree(void* ptr) {
  if (!ptr) return;
  if (!inArena(ptr)) {
    __real_free(ptr);
    return;
  }
  Lock lock;
  noteFreeLocked(ptr);
  tlsf_free(g_tlsf, ptr);
}

void* deviceRealloc(void* ptr, size_t size) {
  if (!ptr) return deviceAlloc(size, 0, "realloc");
  if (!inArena(ptr)) {
    if (!g_profile.enabled || t_hostHeapDepth > 0) return __real_realloc(ptr, size);
    // A host block (e.g. from strdup) the firmware grows: move it into the device heap.
    void* moved = deviceAlloc(size, 0, "realloc");
    if (!moved) return nullptr;
    const size_t old = malloc_usable_size(ptr);
    std::memcpy(moved, ptr, old < size ? old : size);
    __real_free(ptr);
    return moved;
  }
  if (size == 0) {
    deviceFree(ptr);
    return nullptr;
  }
  Lock lock;
  if (g_wifiOn && size > toHost(g_profile.wifiMaxAlloc) && size > tlsf_block_size(ptr)) {
    reportFailureLocked("realloc", size);
    return nullptr;
  }
  const size_t before = tlsf_block_size(ptr);
  void* moved = tlsf_realloc(g_tlsf, ptr, size);
  if (!moved) {
    reportFailureLocked("realloc", size);
    return nullptr;  // original block untouched, as C requires
  }
  g_used -= before + tlsf_alloc_overhead();
  noteAllocLocked(moved);
  return moved;
}

[[noreturn]] void newFailed(size_t size) {
  std::fprintf(stderr,
               "[SIMHEAP] operator new(%zu) could not be satisfied. The device aborts and reboots here "
               "(new is not nothrow on ESP32); use makeUniqueNoThrow or new (std::nothrow).\n",
               size);
  std::fflush(stderr);
  std::abort();
}

void throttle(double& debtSeconds, size_t bytes, uint32_t kbps) {
  if (kbps == 0 || bytes == 0) return;
  debtSeconds += static_cast<double>(bytes) / (static_cast<double>(kbps) * 1024.0);
  if (debtSeconds >= 0.002) {
    const auto wait = std::chrono::duration<double>(debtSeconds);
    debtSeconds = 0;
    std::this_thread::sleep_for(wait);
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// Public hooks
// ---------------------------------------------------------------------------
extern "C" {

int simDeviceLimitsEnabled(void) {
  ensureInit();
  return g_profile.enabled ? 1 : 0;
}

uint32_t simDeviceHeapFree(void) {
  ensureInit();
  if (!g_profile.enabled) return UINT32_MAX;
  Lock lock;
  return static_cast<uint32_t>(toDevice(currentFreeLocked()));
}

uint32_t simDeviceHeapTotal(void) {
  ensureInit();
  return g_profile.enabled ? static_cast<uint32_t>(toDevice(g_initialFree)) : UINT32_MAX;
}

uint32_t simDeviceHeapMinFree(void) {
  ensureInit();
  if (!g_profile.enabled) return UINT32_MAX;
  Lock lock;
  return static_cast<uint32_t>(toDevice(g_minFree));
}

uint32_t simDeviceHeapLargest(void) {
  ensureInit();
  if (!g_profile.enabled) return UINT32_MAX;
  Lock lock;
  return static_cast<uint32_t>(fitSize(toDevice(largestLocked())));
}

void simDeviceTaskStaticCreate(int active) { t_staticTaskCreate = active; }

int simDeviceTaskStackCharge(void* task, uint32_t stackBytes, const char* name) {
  ensureInit();
  if (!g_profile.enabled || t_staticTaskCreate) return 1;
  Lock lock;
  void* stack = arenaAllocLocked(toHost(static_cast<size_t>(stackBytes) + g_profile.taskOverhead), 16, "task stack");
  if (!stack) {
    std::fprintf(stderr, "[SIMHEAP] xTaskCreate(%s, %u B stack) failed: not enough heap for the task\n",
                 name ? name : "?", static_cast<unsigned>(stackBytes));
    return 0;
  }
  for (auto& slot : g_tasks) {
    if (!slot.task) {
      slot.task = task;
      slot.stack = stack;
      return 1;
    }
  }
  return 1;  // more than TASK_SLOTS live tasks: keep the charge, it just is never returned
}

void simDeviceTaskStackRelease(void* task) {
  if (!task || !g_profile.enabled) return;
  void* stack = nullptr;
  {
    Lock lock;
    for (auto& slot : g_tasks) {
      if (slot.task == task) {
        stack = slot.stack;
        slot = TaskSlot{};
        break;
      }
    }
  }
  deviceFree(stack);
}

int simDeviceWifiOn(void) {
  ensureInit();
  if (!g_profile.enabled) return 1;
  Lock lock;
  if (g_wifiOn) return 1;
  // The driver's buffers are many separate blocks; charge them in chunks.
  const size_t chunk = toHost(g_profile.wifiHeap / WIFI_CHUNKS);
  for (int i = 0; i < WIFI_CHUNKS; ++i) {
    g_wifiBlocks[i] = chunk ? arenaAllocLocked(chunk, 0, "wifi init") : nullptr;
    if (chunk && !g_wifiBlocks[i]) {
      for (int j = 0; j < i; ++j) {
        noteFreeLocked(g_wifiBlocks[j]);
        tlsf_free(g_tlsf, g_wifiBlocks[j]);
        g_wifiBlocks[j] = nullptr;
      }
      std::fprintf(stderr, "[SIMHEAP] Wi-Fi start failed: the driver needs %u B of heap\n", g_profile.wifiHeap);
      return 0;
    }
  }
  g_wifiOn = true;
  g_largestDirty = true;
  return 1;
}

void simDeviceWifiOff(void) {
  if (!g_profile.enabled) return;
  Lock lock;
  if (!g_wifiOn) return;
  for (auto& block : g_wifiBlocks) {
    if (block) {
      noteFreeLocked(block);
      tlsf_free(g_tlsf, block);
      block = nullptr;
    }
  }
  g_wifiOn = false;
  g_largestDirty = true;
}

namespace {
int tlsOpen(const void* owner, const size_t session[3], const size_t handshake[3], const char* library);
}

int simDeviceTlsOpen(const void* owner) {
  ensureInit();
  if (!g_profile.enabled) return 1;
  const size_t part = g_profile.tlsHeap / 3;
  const size_t hs = g_profile.tlsHandshakeHeap / 3;
  const size_t session[3] = {part, part, part};
  const size_t handshake[3] = {hs, hs, hs};
  return tlsOpen(owner, session, handshake, "wolfSSL");
}

int simDeviceTlsOpenMbed(const void* owner) {
  ensureInit();
  if (!g_profile.enabled) return 1;
  // mbedTLS keeps a 16 KB input record buffer (plus header) in one block,
  // a 4 KB output buffer and its contexts; the handshake adds certificate
  // parsing and ECDHE temporaries.
  const size_t rest = g_profile.mbedHeap > 16717 + 4429 ? g_profile.mbedHeap - 16717 - 4429 : 0;
  const size_t session[3] = {16717, 4429, rest};
  const size_t hs = g_profile.mbedHandshakeHeap / 3;
  const size_t handshake[3] = {hs, hs, hs};
  return tlsOpen(owner, session, handshake, "mbedTLS");
}

namespace {
int tlsOpen(const void* owner, const size_t sessionSizes[3], const size_t handshakeSizes[3], const char* library) {
  simDeviceTlsClose(owner);
  Lock lock;
  TlsSlot* slot = nullptr;
  for (auto& s : g_tls) {
    if (!s.owner) {
      slot = &s;
      break;
    }
  }
  if (!slot) return 1;
  slot->owner = owner;
  bool ok = true;
  size_t total = 0;
  for (int i = 0; i < 3; ++i) {
    total += sessionSizes[i] + handshakeSizes[i];
    slot->session[i] = ok && sessionSizes[i] ? arenaAllocLocked(toHost(sessionSizes[i]), 0, "tls session") : nullptr;
    ok = ok && (slot->session[i] || !sessionSizes[i]);
  }
  for (int i = 0; i < 3; ++i) {
    slot->handshake[i] =
        ok && handshakeSizes[i] ? arenaAllocLocked(toHost(handshakeSizes[i]), 0, "tls handshake") : nullptr;
    ok = ok && (slot->handshake[i] || !handshakeSizes[i]);
  }
  if (ok) return 1;
  std::fprintf(stderr, "[SIMHEAP] TLS handshake failed: %s runs out of heap (needs %zu B)\n", library, total);
  for (auto* list : {slot->session, slot->handshake}) {
    for (int i = 0; i < 3; ++i) {
      if (list[i]) {
        noteFreeLocked(list[i]);
        tlsf_free(g_tlsf, list[i]);
        list[i] = nullptr;
      }
    }
  }
  slot->owner = nullptr;
  return 0;
}
}  // namespace

void simDeviceTlsHandshakeDone(const void* owner) {
  if (!g_profile.enabled) return;
  Lock lock;
  for (auto& s : g_tls) {
    if (s.owner != owner) continue;
    for (auto& block : s.handshake) {
      if (block) {
        noteFreeLocked(block);
        tlsf_free(g_tlsf, block);
        block = nullptr;
      }
    }
  }
}

void simDeviceTlsClose(const void* owner) {
  if (!g_profile.enabled) return;
  Lock lock;
  for (auto& s : g_tls) {
    if (s.owner != owner) continue;
    for (auto* list : {s.session, s.handshake}) {
      for (int i = 0; i < 3; ++i) {
        if (list[i]) {
          noteFreeLocked(list[i]);
          tlsf_free(g_tlsf, list[i]);
          list[i] = nullptr;
        }
      }
    }
    s.owner = nullptr;
  }
}

void simDeviceNetConnect(int tls) {
  ensureInit();
  if (!g_profile.enabled) return;
  const uint32_t ms = g_profile.netLatencyMs + (tls ? g_profile.tlsHandshakeMs : 0);
  if (ms) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

void simDeviceNetBytes(size_t bytes, int tls) {
  if (!g_profile.enabled) return;
  thread_local double debt = 0;
  throttle(debt, bytes, tls ? g_profile.tlsKBps : g_profile.netKBps);
}

void simDeviceSdBytes(size_t bytes, int write) {
  ensureInit();
  if (!g_profile.enabled) return;
  thread_local double readDebt = 0;
  thread_local double writeDebt = 0;
  if (write)
    throttle(writeDebt, bytes, g_profile.sdWriteKBps);
  else
    throttle(readDebt, bytes, g_profile.sdReadKBps);
}

void simDeviceHostHeapBegin(void) { ++t_hostHeapDepth; }
void simDeviceHostHeapEnd(void) {
  if (t_hostHeapDepth > 0) --t_hostHeapDepth;
}

// --- malloc family (linked with -Wl,--wrap=...) -----------------------------

void* __wrap_malloc(size_t size) { return deviceAlloc(size, 0, "malloc"); }
void __wrap_free(void* ptr) { deviceFree(ptr); }
void* __wrap_calloc(size_t count, size_t size) {
  if (size && count > SIZE_MAX / size) return nullptr;
  void* ptr = deviceAlloc(count * size, 0, "calloc");
  if (ptr) std::memset(ptr, 0, count * size);
  return ptr;
}
void* __wrap_realloc(void* ptr, size_t size) { return deviceRealloc(ptr, size); }
int __wrap_posix_memalign(void** out, size_t align, size_t size) {
  void* ptr = deviceAlloc(size, align, "posix_memalign");
  if (!ptr) return ENOMEM;
  *out = ptr;
  return 0;
}
void* __wrap_aligned_alloc(size_t align, size_t size) { return deviceAlloc(size, align, "aligned_alloc"); }
void* __wrap_memalign(size_t align, size_t size) { return deviceAlloc(size, align, "memalign"); }

// --- operator new (linked with -Wl,--wrap=_Znwm and friends) --------------
// Wrapping instead of replacing operator new keeps shared host libraries
// (SDL, Mesa/LLVM, libstdc++ internals) on the host heap. Only code linked into
// the program, the firmware, allocates from the device model.
void* __wrap__Znwm(size_t size) {
  void* p = deviceAlloc(size, 0, "operator new");
  if (!p) newFailed(size);
  return p;
}
void* __wrap__Znam(size_t size) {
  void* p = deviceAlloc(size, 0, "operator new[]");
  if (!p) newFailed(size);
  return p;
}
void* __wrap__ZnwmRKSt9nothrow_t(size_t size, const std::nothrow_t&) { return deviceAlloc(size, 0, "new(nothrow)"); }
void* __wrap__ZnamRKSt9nothrow_t(size_t size, const std::nothrow_t&) { return deviceAlloc(size, 0, "new[](nothrow)"); }
void* __wrap__ZnwmSt11align_val_t(size_t size, std::align_val_t align) {
  void* p = deviceAlloc(size, static_cast<size_t>(align), "operator new");
  if (!p) newFailed(size);
  return p;
}
void* __wrap__ZnamSt11align_val_t(size_t size, std::align_val_t align) {
  return __wrap__ZnwmSt11align_val_t(size, align);
}
void* __wrap__ZnwmSt11align_val_tRKSt9nothrow_t(size_t size, std::align_val_t align, const std::nothrow_t&) {
  return deviceAlloc(size, static_cast<size_t>(align), "new(nothrow)");
}
void* __wrap__ZnamSt11align_val_tRKSt9nothrow_t(size_t size, std::align_val_t align, const std::nothrow_t&) {
  return deviceAlloc(size, static_cast<size_t>(align), "new[](nothrow)");
}

// size_t is unsigned int on a 32-bit host: the same operators, other names.
#if SIZE_MAX == UINT32_MAX
void* __wrap__Znwj(size_t size) { return __wrap__Znwm(size); }
void* __wrap__Znaj(size_t size) { return __wrap__Znam(size); }
void* __wrap__ZnwjRKSt9nothrow_t(size_t size, const std::nothrow_t& t) { return __wrap__ZnwmRKSt9nothrow_t(size, t); }
void* __wrap__ZnajRKSt9nothrow_t(size_t size, const std::nothrow_t& t) { return __wrap__ZnamRKSt9nothrow_t(size, t); }
void* __wrap__ZnwjSt11align_val_t(size_t size, std::align_val_t a) { return __wrap__ZnwmSt11align_val_t(size, a); }
void* __wrap__ZnajSt11align_val_t(size_t size, std::align_val_t a) { return __wrap__ZnamSt11align_val_t(size, a); }
void* __wrap__ZnwjSt11align_val_tRKSt9nothrow_t(size_t size, std::align_val_t a, const std::nothrow_t& t) {
  return __wrap__ZnwmSt11align_val_tRKSt9nothrow_t(size, a, t);
}
void* __wrap__ZnajSt11align_val_tRKSt9nothrow_t(size_t size, std::align_val_t a, const std::nothrow_t& t) {
  return __wrap__ZnamSt11align_val_tRKSt9nothrow_t(size, a, t);
}
#endif

// Host realloc for the simulator library (its references are renamed to this).
void* __simhost_realloc(void* ptr, size_t size) {
  if (ptr && inArena(ptr)) return deviceRealloc(ptr, size);
  return __real_realloc(ptr, size);
}

}  // extern "C"

// --- replacement operator delete --------------------------------------------
// Replaced process-wide and routed by address, so a block is returned to the
// heap it came from whichever library frees it (e.g. libstdc++ deleting a
// std::thread state the firmware allocated).
void operator delete(void* p) noexcept { deviceFree(p); }
void operator delete[](void* p) noexcept { deviceFree(p); }
void operator delete(void* p, size_t) noexcept { deviceFree(p); }
void operator delete[](void* p, size_t) noexcept { deviceFree(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { deviceFree(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { deviceFree(p); }
void operator delete(void* p, std::align_val_t) noexcept { deviceFree(p); }
void operator delete[](void* p, std::align_val_t) noexcept { deviceFree(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { deviceFree(p); }
void operator delete[](void* p, size_t, std::align_val_t) noexcept { deviceFree(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { deviceFree(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { deviceFree(p); }

#endif  // SIMULATOR
