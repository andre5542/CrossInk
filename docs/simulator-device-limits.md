# Simulator device limits (X3/X4)

`pio run -e simulator` now behaves like an Xteink X3/X4 (ESP32-C3, no PSRAM)
by default: the firmware gets the device's heap, Wi-Fi and TLS take the heap
they take on the device, task stacks come out of that heap, and network and
SD transfers run at device speed. A flow that runs out of memory on the reader
now runs out of memory in the simulator too, instead of quietly using the
host's gigabytes.

Turn it off for one run with `CROSSPOINT_SIM_DEVICE_LIMITS=0`. The S3 profiles
(`sticky-simulator`, `x4-pro-simulator`) leave it off unless that variable is
`1`.

## How it works

`src/simulator/DeviceLimits.cpp` owns a fixed block of "device RAM" managed by
TLSF, the allocator ESP-IDF itself uses, split into the same two regions as
the C3 heap. `scripts/simulator_device_limits.py` links the firmware's
`malloc`/`free`/`new` into it (`-Wl,--wrap`), keeps the simulator library's
own host buffers (SDL frames, screenshots, the whole-file buffers of the curl
download shims) on the host heap, and patches the simulator library so that:

| Device behaviour | Simulator hook |
| --- | --- |
| `ESP.getFreeHeap/getHeapSize/getMinFreeHeap/getMaxAllocHeap`, `heap_caps_*` | Read from the model. `maxAlloc` is rounded down to a TLSF size class, as ESP-IDF reports it (that is why real logs show 65524, 102388, 114676). |
| `malloc` fails | Returns `NULL`. |
| `new` fails | Aborts with a `[SIMHEAP] operator new(N) could not be satisfied` line: the device aborts and reboots there too. |
| `xTaskCreate` | Charges the stack plus TCB; fails with `errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY` when it does not fit. `xTaskCreateStatic` charges nothing. |
| Wi-Fi on (`WiFi.mode/begin/softAP`) | Charges the driver's buffers in 8 blocks; while on, no single allocation larger than the measured largest block succeeds. |
| wolfSSL connection (`SecureClient`, KOReader/Storyteller sync) | Charges the session, plus a transient handshake peak returned after the handshake. |
| ESP HTTP client (`esp_http_client_*`: OTA, the mbedTLS asset fallback) | Charges an mbedTLS session that needs one 16.7 KB block for its record buffer. |
| Network | Connect latency, TLS handshake time, plain and TLS throughput. |
| SD card | Read and write throughput. |

`CROSSPOINT_SIM_HEAP_BACKTRACE=1` prints the call stack of each failed
allocation (resolve the addresses with `addr2line -C -f -e .pio/build/simulator/program`).

## The numbers

| Variable | Default | Source |
| --- | --- | --- |
| `CROSSPOINT_SIM_HEAP_MAIN` | 235952 | This firmware's `default` build: `.dram0.heap_start` is 0x3FCA2D60 and the C3's usable DRAM ends at 0x3FCDC710. |
| `CROSSPOINT_SIM_HEAP_SECOND` | 8192 | The ROM startup-stack region ESP-IDF adds to the heap after boot. |
| `CROSSPOINT_SIM_HEAP_RESERVE` | 83968 | Heap the device spends on things the simulator does not allocate (ESP-IDF tasks, driver buffers, SdFat). Chosen so the home screen shows what X3/X4 logs show: about 134 KB free and a 131 KB largest block in the simulator, against 126-150 KB free and 102-114 KB largest on devices ([crosspoint-reader#2737](https://github.com/crosspoint-reader/crosspoint-reader/issues/2737), [#4754](https://github.com/crosspoint-reader/crosspoint-reader/issues/4754)). |
| `CROSSPOINT_SIM_WIFI_HEAP` | 51200 | "The Wi-Fi stack consumes ~50 KB on entry" on an X4 ([#4754](https://github.com/crosspoint-reader/crosspoint-reader/issues/4754)). |
| `CROSSPOINT_SIM_WIFI_MAX_ALLOC` | 65524 | Largest block with Wi-Fi on, same X4 logs. |
| `CROSSPOINT_SIM_TLS_HEAP` / `_TLS_HANDSHAKE_HEAP` | 22528 / 12288 | Estimate. The firmware's own TLS gate (`KOReaderSyncClient::MIN_FREE_HEAP_FOR_TLS`, 35 KB free and a 20 KB block) was set from device runs; with these figures a handshake needs 34 KB. Replace with a measurement when one exists. |
| `CROSSPOINT_SIM_MBEDTLS_HEAP` / `_MBEDTLS_HANDSHAKE_HEAP` | 30720 / 12288 | Estimate: mbedTLS's 16 KB input and 4 KB output record buffers plus contexts; `AssetDownloadActivity` notes the ESP HTTP client "wants 64 KiB free and a 32 KiB block". |
| `CROSSPOINT_SIM_TASK_OVERHEAD` | 352 | FreeRTOS TCB on RISC-V. |
| `CROSSPOINT_SIM_NET_KBPS` / `_TLS_KBPS` | 600 / 250 | Estimate for a C3 on 2.4 GHz Wi-Fi, plain HTTP and wolfSSL. |
| `CROSSPOINT_SIM_NET_LATENCY_MS` / `_TLS_HANDSHAKE_MS` | 30 / 700 | Estimate. |
| `CROSSPOINT_SIM_SD_READ_KBPS` / `_SD_WRITE_KBPS` | 1200 / 400 | Estimate for SPI SD through SdFat. `0` turns a throttle off. |

Every variable can also come from a `KEY=VALUE` file named by
`CROSSPOINT_SIM_DEVICE_PROFILE`. `tools/device-rig/calibrate_heap.py` writes
one from a real reader's serial log (see `tools/device-rig/README.md`).

## Limits of the model

- **64-bit hosts.** Pointers, `std::string`, `std::vector` and `std::function`
  are about twice as large on a 64-bit PC as on the 32-bit C3. Measured on
  this firmware, the settings screen uses 1.68x more heap on x86-64 than on a
  32-bit build, the home screen 1.08x. The 64-bit simulator therefore counts
  1.35 host bytes as one device byte (`CROSSPOINT_SIM_HOST_SCALE_PERCENT`,
  default 135), so numbers it prints are device-equivalent but approximate:
  pointer-heavy screens are still a little pessimistic, byte buffers a little
  optimistic.
- **Exact layout: `pio run -e simulator-c3`.** A 32-bit (`-m32`) simulator has
  the C3's pointer and container sizes, so its heap figures need no scaling.
  It needs i386 SDL2/OpenSSL and a 32-bit wolfSSL; on Debian/Ubuntu run
  `scripts/setup_simulator_c3.sh` once, then build with
  `PLATFORMIO_BUILD_FLAGS="-Wno-narrowing -D__LINUX__" pio run -e simulator-c3`
  and run `.pio/build/simulator-c3/program`. Use it to confirm an
  out-of-memory seen on the 64-bit build before treating it as a bug.
- The reserve is a single block, so it does not reproduce the fragmentation
  pattern of ESP-IDF's own boot allocations; the Wi-Fi largest-block cap stands
  in for the fragmentation Wi-Fi causes.
- Stack depth inside a task is not limited by this model (the simulator's
  existing stack check covers that).
- Speeds are averages; real Wi-Fi varies with signal.
- The simulator's OTA check is a stub that reports "no update", so the OTA
  download itself is not exercised; the Wi-Fi and network-boot steps before it
  are.

`scripts/run_simulator_smoke_test.py` turns the limits off unless it is given
`--device-limits`: the smoke test runs inside the firmware and keeps test-only
copies (settings lists, JSON documents) alive beside the screens it drives,
which a reader never does. With `--device-limits` the full default smoke run
passes, with a low-water of about 7 KB.

`CROSSPOINT_SIM_HEAP_LOG=1` prints a `[SIMHEAP] low-water` line each time free
heap reaches a new low (in 4 KB steps), which is the quickest way to see how
close a flow comes to the limit.

## Flows checked with the limits on

| Flow | 64-bit low-water (free / largest) | 32-bit (`simulator-c3`) |
| --- | --- | --- |
| Boot to home | 134 KB / 131 KB | 130 KB / 125 KB |
| Storyteller "Download all" (18 books incl. a 24 MB EPUB, then a 300-book collection) | 76 KB / 72 KB | 80 KB / 76 KB |
| Check for Updates (network boot, Wi-Fi) | 94 KB free, 64.5 KB largest with Wi-Fi up | - |
| OPDS: Project Gutenberg over HTTPS, browse and download | 51 KB / 48 KB | - |
| Settings > Download Languages > German (live GitHub catalog over TLS) | 47 KB / 46 KB | 43 KB / 43 KB |
| `run_simulator_smoke_test.py --online-updates --device-limits` | 29 KB | 58 KB (failed at 34 KB largest block before the settings-capacity fix) |

