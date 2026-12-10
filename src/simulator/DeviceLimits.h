#pragma once

// Simulator-only model of the Xteink X3/X4's ESP32-C3 limits: its internal
// heap (size, the two separate heap regions, and TLSF fragmentation), the heap
// that Wi-Fi, each TLS session and each FreeRTOS task stack take, and the speed
// of Wi-Fi and the SD card. scripts/simulator_device_limits.py wires these
// hooks into the simulator library; docs/simulator-device-limits.md lists the
// numbers, where each one comes from, and the environment variables that
// change them.

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// True when the device heap model is active (default for X3/X4 profiles).
int simDeviceLimitsEnabled(void);

// Heap figures as ESP.getFreeHeap()/getHeapSize()/getMinFreeHeap()/
// getMaxAllocHeap() report them on the device. With the model off they return
// UINT32_MAX so callers keep their previous values.
uint32_t simDeviceHeapFree(void);
uint32_t simDeviceHeapTotal(void);
uint32_t simDeviceHeapMinFree(void);
uint32_t simDeviceHeapLargest(void);

// FreeRTOS task stacks come from the heap on the device. Returns 0 when the
// stack does not fit, which xTaskCreate reports as a failure.
int simDeviceTaskStackCharge(void* task, uint32_t stackBytes, const char* name);
void simDeviceTaskStackRelease(void* task);
// xTaskCreateStatic uses caller-provided storage: no heap charge.
void simDeviceTaskStaticCreate(int active);

// Wi-Fi driver buffers while the radio is on. On returns 0 when the driver's
// buffers do not fit, which WiFi.begin()/mode() report as a failure.
int simDeviceWifiOn(void);
void simDeviceWifiOff(void);

// One TLS session. Open charges the session plus the handshake's transient
// peak; HandshakeDone returns the transient part; Close returns the rest.
// Open returns 0 when the heap cannot hold the handshake. The wolfSSL figures
// apply to SecureClient; the Mbed variant (ESP HTTP client, OTA) is larger and
// needs one 16 KB record buffer in a single block.
int simDeviceTlsOpen(const void* owner);
int simDeviceTlsOpenMbed(const void* owner);
void simDeviceTlsHandshakeDone(const void* owner);
void simDeviceTlsClose(const void* owner);

// Throughput: sleep so the caller sees the device's Wi-Fi and SD speeds.
void simDeviceNetConnect(int tls);
void simDeviceNetBytes(size_t bytes, int tls);
void simDeviceSdBytes(size_t bytes, int write);

// Host-only buffers the simulator keeps for its own shims (a whole HTTP
// response fetched through curl, for instance) are not device RAM: allocations
// on this thread between Begin and End use the host heap.
void simDeviceHostHeapBegin(void);
void simDeviceHostHeapEnd(void);

#ifdef __cplusplus
}

struct SimHostHeapScope {
  SimHostHeapScope() { simDeviceHostHeapBegin(); }
  ~SimHostHeapScope() { end(); }
  void end() {
    if (active) simDeviceHostHeapEnd();
    active = false;
  }
  bool active = true;
};
#endif
