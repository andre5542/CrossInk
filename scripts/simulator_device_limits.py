"""
PlatformIO pre-build script: make the simulator behave like an X3/X4 (ESP32-C3)
by default. The model itself is src/simulator/DeviceLimits.cpp; this script
wires it into the simulator library and the link.

1. Link flags: the firmware's malloc/calloc/realloc/free, aligned variants and
   operator new are linked with -Wl,--wrap so they allocate from the model's
   device-sized heap. Shared host libraries (SDL, Mesa) keep the host heap.
   DeviceLimits.cpp replaces operator delete, routed by address.
2. Pre-link step: the simulator library's own objects (SDL screenshots, log
   capture, HTTP shims) are host-side helpers, not device RAM. objcopy renames
   their malloc/new references back to the host allocator.
3. Header and source patches (idempotent, each guarded by a marker) in the
   downloaded simulator library: ESP/heap_caps figures come from the model,
   xTaskCreate charges the task stack, Wi-Fi on/off charges the driver, each
   TLS session charges wolfSSL's heap, and network/SD reads and writes are
   paced to the device's speeds.

When an anchor is missing (the simulator library changed), that patch is
skipped with a message; the rest still applies.
CROSSPOINT_SIM_DEVICE_LIMITS=0 at run time turns the model off.
"""

try:
    Import("env")  # noqa: F821 (SCons-injected global)
except NameError:
    env = None
import os
import shutil
import subprocess

MARKER = "crossink-device-limits"
INCLUDE = '#include "simulator/DeviceLimits.h" // %s\n' % MARKER

WRAPPED = ["malloc", "free", "calloc", "realloc", "posix_memalign", "aligned_alloc", "memalign"]
HOST_ALLOC = ["malloc", "calloc", "posix_memalign", "aligned_alloc", "memalign"]
# Itanium-mangled operator new variants the simulator library may reference.
NEW = [
    "_Znwm",
    "_Znam",
    "_ZnwmRKSt9nothrow_t",
    "_ZnamRKSt9nothrow_t",
    "_ZnwmSt11align_val_t",
    "_ZnamSt11align_val_t",
    "_ZnwmSt11align_val_tRKSt9nothrow_t",
    "_ZnamSt11align_val_tRKSt9nothrow_t",
]
# The same operators where size_t is unsigned int (a 32-bit host build).
NEW += [sym.replace("_Znwm", "_Znwj").replace("_Znam", "_Znaj") for sym in NEW]

# (relative path, unique anchor, replacement). The replacement must contain the
# anchor's semantics; MARKER in the file means the file is already patched.
PATCHES = {
    "Arduino.h": [
        (
            "struct ESPMock {",
            INCLUDE + "struct ESPMock {",
        ),
        (
            "  uint32_t getMinFreeHeap() {\n",
            "  uint32_t getMinFreeHeap() {\n    if (simDeviceLimitsEnabled()) return simDeviceHeapMinFree();\n",
        ),
    ],
    "esp_heap_caps.h": [
        (
            "} // namespace simulator_heap\n",
            "} // namespace simulator_heap\n\n" + INCLUDE +
            "// Internal-RAM requests use the device heap model when it is on.\n"
            "inline bool simDeviceOwnsCaps(const uint32_t caps) {\n"
            "  return simDeviceLimitsEnabled() &&\n"
            "         &simulator_heap::capabilityPoolFor(caps) == &simulator_heap::internal;\n"
            "}\n",
        ),
        (
            "inline size_t heap_caps_get_total_size(const uint32_t caps) {\n",
            "inline size_t heap_caps_get_total_size(const uint32_t caps) {\n"
            "  if (simDeviceOwnsCaps(caps)) return simDeviceHeapTotal();\n",
        ),
        (
            "inline size_t heap_caps_get_free_size(const uint32_t caps) {\n",
            "inline size_t heap_caps_get_free_size(const uint32_t caps) {\n"
            "  if (simDeviceOwnsCaps(caps)) return simDeviceHeapFree();\n",
        ),
        (
            "inline size_t heap_caps_get_largest_free_block(const uint32_t caps) {\n",
            "inline size_t heap_caps_get_largest_free_block(const uint32_t caps) {\n"
            "  if (simDeviceOwnsCaps(caps)) return simDeviceHeapLargest();\n",
        ),
        (
            "inline void *heap_caps_malloc(const size_t bytes, const uint32_t caps) {\n",
            "inline void *heap_caps_malloc(const size_t bytes, const uint32_t caps) {\n"
            "  if (simDeviceOwnsCaps(caps)) return bytes ? std::malloc(bytes) : nullptr;\n",
        ),
        (
            "                                     const uint32_t caps) {\n",
            "                                     const uint32_t caps) {\n"
            "  if (simDeviceOwnsCaps(caps)) {\n"
            "    void *pointer = nullptr;\n"
            "    return bytes && posix_memalign(&pointer, alignment, bytes) == 0 ? pointer : nullptr;\n"
            "  }\n",
        ),
    ],
    "esp_system.h": [
        (
            "inline uint32_t esp_get_free_heap_size() { return 1000000; }",
            INCLUDE + "inline uint32_t esp_get_free_heap_size() {\n"
            "  return simDeviceLimitsEnabled() ? simDeviceHeapFree() : 1000000;\n}",
        ),
    ],
    "freertos/task.h": [
        (
            '#include "FreeRTOS.h"\n',
            '#include "FreeRTOS.h"\n' + INCLUDE,
        ),
        (
            "  auto *h = new SimTaskHandle();\n",
            "  auto *h = new SimTaskHandle();\n"
            "  // On the device the stack and TCB come from the heap.\n"
            "  if (!simDeviceTaskStackCharge(h, stackDepth, name)) {\n"
            "    delete h;\n"
            "    if (handle)\n"
            "      *handle = nullptr;\n"
            "    return -1; // errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY\n"
            "  }\n",
        ),
        (
            "  TaskHandle_t handle = nullptr;\n"
            "  return xTaskCreate(fn, name, stackDepth, param, priority, &handle) == pdPASS\n",
            "  TaskHandle_t handle = nullptr;\n"
            "  simDeviceTaskStaticCreate(1);\n"
            "  const bool created = xTaskCreate(fn, name, stackDepth, param, priority, &handle) == pdPASS;\n"
            "  simDeviceTaskStaticCreate(0);\n"
            "  return created\n",
        ),
        (
            "inline void vTaskDelete(TaskHandle_t h) {\n",
            "inline void vTaskDelete(TaskHandle_t h) {\n"
            "  simDeviceTaskStackRelease(h ? h : xTaskGetCurrentTaskHandle());\n",
        ),
    ],
    "WiFi.h": [
        (
            "public:\n  wl_status_t begin(const char *ssid = nullptr, const char *pass = nullptr) {\n",
            "public:\n  wl_status_t begin(const char *ssid = nullptr, const char *pass = nullptr) {\n"
            "    if (!simDeviceWifiOn()) {\n"
            "      currentStatus = WL_CONNECT_FAILED;\n"
            "      return currentStatus;\n"
            "    }\n",
        ),
        (
            "  bool mode(wifi_mode_t mode) {\n",
            "  bool mode(wifi_mode_t mode) {\n"
            "    if (mode == WIFI_OFF)\n"
            "      simDeviceWifiOff();\n"
            "    else if (!simDeviceWifiOn())\n"
            "      return false;\n",
        ),
        (
            "    (void)wifioff;\n    (void)eraseap;\n",
            "    if (wifioff)\n      simDeviceWifiOff();\n    (void)eraseap;\n",
        ),
        (
            "    (void)max_connection;\n",
            "    (void)max_connection;\n"
            "    if (!simDeviceWifiOn()) {\n"
            "      currentStatus = WL_CONNECT_FAILED;\n"
            "      return false;\n"
            "    }\n",
        ),
        (
            "  bool softAPdisconnect(bool wifioff = false) {\n    (void)wifioff;\n",
            "  bool softAPdisconnect(bool wifioff = false) {\n    if (wifioff)\n      simDeviceWifiOff();\n",
        ),
        (
            "#pragma once\n",
            "#pragma once\n" + INCLUDE,
        ),
    ],
    "SecureClient.cpp": [
        (
            "#include <SecureClient.h>\n",
            "#include <SecureClient.h>\n" + INCLUDE,
        ),
        (
            "  auto *ctx = SSL_CTX_new(TLS_client_method());\n",
            "  // wolfSSL's session and handshake heap on the device.\n"
            "  if (!simDeviceTlsOpen(this)) {\n"
            "    stop();\n"
            "    return 0;\n"
            "  }\n"
            "  simDeviceNetConnect(1);\n"
            "  auto *ctx = SSL_CTX_new(TLS_client_method());\n",
        ),
        (
            "    if (result == 1) {\n      _connected = true;\n",
            "    if (result == 1) {\n      simDeviceTlsHandshakeDone(this);\n      _connected = true;\n",
        ),
        (
            "  if (n > 0)\n    return n;\n  if (!wantsIo(ssl, n))\n    stop();\n  return -1;\n}\nint SecureClient::read() {",
            "  if (n > 0) {\n    simDeviceNetBytes(static_cast<size_t>(n), 1);\n    return n;\n  }\n"
            "  if (!wantsIo(ssl, n))\n    stop();\n  return -1;\n}\nint SecureClient::read() {",
        ),
        (
            "void SecureClient::stop() {\n",
            "void SecureClient::stop() {\n  simDeviceTlsClose(this);\n",
        ),
    ],
    "WiFiClient.cpp": [
        (
            "int WiFiClient::connect(const char *host, uint16_t port) {\n  stop();\n",
            INCLUDE + "int WiFiClient::connect(const char *host, uint16_t port) {\n  stop();\n  simDeviceNetConnect(0);\n",
        ),
        (
            "  const auto n = recv(fd_, data, size, 0);\n",
            "  const auto n = recv(fd_, data, size, 0);\n"
            "  if (n > 0)\n    simDeviceNetBytes(static_cast<size_t>(n), 0);\n",
        ),
    ],
    "esp_http_client.h": [
        (
            "inline esp_http_client_handle_t\nesp_http_client_init(",
            INCLUDE + "inline esp_http_client_handle_t\nesp_http_client_init(",
        ),
        (
            "  size_t bodyOffset = 0;\n  bool opened = false;\n};\n",
            "  size_t bodyOffset = 0;\n  bool opened = false;\n  bool simTls = false;\n};\n",
        ),
        # perform(): one whole request (OTA). curl's response buffer is host
        # memory; the device holds an mbedTLS session for the duration.
        (
            "  const char *method = methodName(handle->config.method);\n"
            "  sim_http_fetch::Response response;\n",
            "  const char *method = methodName(handle->config.method);\n"
            "  const bool simTls = std::strncmp(handle->config.url, \"https:\", 6) == 0;\n"
            "  if (simTls && !simDeviceTlsOpenMbed(handle))\n"
            "    return ESP_FAIL;\n"
            "  simDeviceNetConnect(simTls);\n"
            "  struct SimTlsRelease {\n"
            "    const void *owner;\n"
            "    ~SimTlsRelease() { simDeviceTlsClose(owner); }\n"
            "  } simTlsRelease{handle};\n"
            "  SimHostHeapScope simHostHeap;\n"
            "  sim_http_fetch::Response response;\n",
        ),
        (
            "  handle->contentLength = static_cast<int>(response.body.size());\n\n"
            "  if (handle->config.event_handler && !response.body.empty()) {\n",
            "  handle->contentLength = static_cast<int>(response.body.size());\n"
            "  simHostHeap.end();\n"
            "  simDeviceTlsHandshakeDone(handle);\n"
            "  simDeviceNetBytes(response.body.size(), simTls);\n\n"
            "  if (handle->config.event_handler && !response.body.empty()) {\n",
        ),
        # open(): the session stays until close()/cleanup().
        (
            "  using namespace sim_http_client_detail;\n"
            "  sim_http_fetch::Response response;\n"
            "  std::string basicAuth;\n",
            "  using namespace sim_http_client_detail;\n"
            "  const bool simTls = std::strncmp(handle->config.url, \"https:\", 6) == 0;\n"
            "  if (simTls && !simDeviceTlsOpenMbed(handle))\n"
            "    return ESP_FAIL;\n"
            "  simDeviceNetConnect(simTls);\n"
            "  handle->simTls = simTls;\n"
            "  SimHostHeapScope simHostHeap;\n"
            "  sim_http_fetch::Response response;\n"
            "  std::string basicAuth;\n",
        ),
        (
            "          handle->postField.empty() ? nullptr : handle->postField.c_str(),\n"
            "          response))\n"
            "    return ESP_FAIL;\n"
            "  handle->statusCode = response.statusCode;\n"
            "  handle->responseBody = std::move(response.body);\n",
            "          handle->postField.empty() ? nullptr : handle->postField.c_str(),\n"
            "          response)) {\n"
            "    simDeviceTlsClose(handle);\n"
            "    return ESP_FAIL;\n"
            "  }\n"
            "  simDeviceTlsHandshakeDone(handle);\n"
            "  handle->statusCode = response.statusCode;\n"
            "  handle->responseBody = std::move(response.body);\n",
        ),
        (
            "  std::memcpy(buf, handle->responseBody.data() + handle->bodyOffset, toRead);\n",
            "  std::memcpy(buf, handle->responseBody.data() + handle->bodyOffset, toRead);\n"
            "  simDeviceNetBytes(toRead, handle->simTls);\n",
        ),
        (
            "  handle->responseBody.clear();\n  handle->bodyOffset = 0;\n  handle->opened = false;\n",
            "  handle->responseBody.clear();\n  handle->responseBody.shrink_to_fit();\n"
            "  handle->bodyOffset = 0;\n  handle->opened = false;\n  simDeviceTlsClose(handle);\n",
        ),
        (
            "inline esp_err_t esp_http_client_cleanup(esp_http_client_handle_t handle) {\n",
            "inline esp_err_t esp_http_client_cleanup(esp_http_client_handle_t handle) {\n"
            "  simDeviceTlsClose(handle);\n",
        ),
    ],
    "HTTPClient.h": [
        (
            "class HTTPClient {",
            INCLUDE + "class HTTPClient {",
        ),
        # KOReader sync's simulator path: wolfSSL on the device, curl here.
        (
            "    sim_http_fetch::Response response;\n"
            "    if (!sim_http_fetch::fetch(url_, method, headers_, basicAuth_, body,\n"
            "                               response)) {\n",
            "    const bool simTls = url_.rfind(\"https:\", 0) == 0;\n"
            "    if (simTls && !simDeviceTlsOpen(this)) {\n"
            "      statusCode_ = 0;\n"
            "      return -1; // HTTPC_ERROR_CONNECTION_REFUSED\n"
            "    }\n"
            "    simDeviceNetConnect(simTls);\n"
            "    struct SimTlsRelease {\n"
            "      const void *owner;\n"
            "      ~SimTlsRelease() { simDeviceTlsClose(owner); }\n"
            "    } simTlsRelease{this};\n"
            "    sim_http_fetch::Response response;\n"
            "    {\n"
            "      SimHostHeapScope simHostHeap;\n"
            "      if (!sim_http_fetch::fetch(url_, method, headers_, basicAuth_, body, response))\n"
            "        response.statusCode = -1;\n"
            "    }\n"
            "    simDeviceNetBytes(response.body.size(), simTls);\n"
            "    if (response.statusCode == -1) {\n",
        ),
    ],
    # The SDL upload and screenshot capture run on the simulator's main thread
    # between firmware loop() calls; their buffers are host memory.
    "HalDisplay.cpp": [
        (
            '#include "HalDisplay.h"\n',
            '#include "HalDisplay.h"\n' + INCLUDE,
        ),
        (
            "void HalDisplay::presentIfNeeded() {\n",
            "void HalDisplay::presentIfNeeded() {\n  SimHostHeapScope simHostHeap;\n",
        ),
    ],
    "HalStorage.cpp": [
        (
            "  ssize_t n = ::read(impl->fd, buf, count);\n  return (int)n;\n",
            "  ssize_t n = ::read(impl->fd, buf, count);\n"
            "  if (n > 0)\n    simDeviceSdBytes(static_cast<size_t>(n), 0);\n  return (int)n;\n",
        ),
        (
            "  ssize_t n = ::write(impl->fd, buf, count);\n  return n < 0 ? 0 : (size_t)n;\n",
            "  ssize_t n = ::write(impl->fd, buf, count);\n"
            "  if (n > 0)\n    simDeviceSdBytes(static_cast<size_t>(n), 1);\n  return n < 0 ? 0 : (size_t)n;\n",
        ),
    ],
}


def patch_file(path, edits):
    if not os.path.exists(path):
        print("simulator_device_limits: %s missing; skipped" % os.path.basename(path))
        return
    with open(path) as f:
        text = f.read()
    if MARKER in text:
        return
    applied = 0
    for anchor, replacement in edits:
        if text.count(anchor) != 1:
            print("simulator_device_limits: anchor not found once in %s; part skipped:\n  %r"
                  % (os.path.basename(path), anchor[:70]))
            continue
        text = text.replace(anchor, replacement)
        applied += 1
    if applied and MARKER not in text:
        # Mark the file even when no edit carried the include line.
        text = "// %s\n" % MARKER + text
    if applied:
        with open(path, "w") as f:
            f.write(text)
        print("simulator_device_limits: patched %s (%d/%d)" % (os.path.basename(path), applied, len(edits)))


def patch_library(libdeps_dir):
    src = os.path.join(libdeps_dir, "simulator", "src")
    for rel, edits in PATCHES.items():
        patch_file(os.path.join(src, rel), edits)


def host_allocator_for_simulator_library(target, source, env):
    """Point the simulator library's own malloc/new back at the host heap."""
    objcopy = shutil.which("objcopy")
    if not objcopy:
        print("simulator_device_limits: objcopy not found; simulator library buffers count as device heap")
        return
    build_dir = env.subst("$BUILD_DIR")
    for root, _dirs, files in os.walk(build_dir):
        for name in files:
            if name != "libsimulator.a":
                continue
            archive = os.path.join(root, name)
            args = [objcopy]
            # Allocation only: free/delete stay routed by address, so a block
            # handed between firmware and library is always freed correctly.
            for sym in HOST_ALLOC:
                args += ["--redefine-sym", "%s=__real_%s" % (sym, sym)]
            args += ["--redefine-sym", "realloc=__simhost_realloc"]
            for sym in NEW:
                args += ["--redefine-sym", "%s=__real_%s" % (sym, sym)]
            subprocess.check_call(args + [archive])
            print("simulator_device_limits: simulator library uses the host heap (%s)" % os.path.relpath(archive))


if env is not None:
    patch_library(os.path.join(env.subst("$PROJECT_LIBDEPS_DIR"), env.subst("$PIOENV")))
    env.Append(LINKFLAGS=["-Wl,--wrap=%s" % sym for sym in WRAPPED + NEW])
    # $PROGPATH is not defined yet in a pre: script; name the program directly.
    env.AddPreAction(os.path.join("$BUILD_DIR", "${PROGNAME}${PROGSUFFIX}"), host_allocator_for_simulator_library)
