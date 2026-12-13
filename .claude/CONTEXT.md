# CrossPoint Reader — Durable Context

Keep this file focused on repo-specific gotchas that are worth reusing in future sessions.

## FreeInk SDK

Refer to https://freeink.org/llms.txt for guidance.

## Simulator

- Simulator patches belong in the adjacent `crossink-simulator` repo.
- The valid local simulator env in this repo is `simulator`, and `pio run -e simulator` currently builds cleanly.
- The simulator `PNGdec` stub in `crossink-simulator/src/PNGdec.h` needs to mirror the real API shape used by app code, including `hasAlpha()` and `getTransparentColor()`, even though decode still fails intentionally.
- Known simulator limits:
  - The simulator builds the real JPEGDEC, PNGdec and AnimatedGIF (`lib_ignore` is only `hal`, `WebSockets`); Linux/GCC needs `-D__LINUX__` from `platformio.local.ini`.
  - `esp_deep_sleep_start()` is a no-op in simulator.
  - `HalStorage` uses POSIX file access under `./fs_` and allows multiple readers, unlike real hardware.

## Real Hardware / Storage

- SdFat on hardware allows only one open reader per file path at a time. If a fallback needs to reopen the same file, close the first handle before reopening.

## Rendering / Reader Pipeline

- `lib/Epub/Epub/Page.cpp`: images must render only in `GfxRenderer::BW`; grayscale passes are text anti-aliasing passes only.
- Kindle EPUBs may contain paired high-res and old-Kindle fallback images. `ChapterHtmlSlimParser` should skip `<img>` nodes with `data-AmznRemoved-M8` to avoid duplicate stacked images.
- After image/layout pipeline changes that affect cached EPUB output, clear the affected `.crosspoint/epub_<hash>/` cache if behavior looks stale.

## UI Consistency

- Use FreeInkUI SDK components and input routing for list-style screens where possible. Row rendering, touch targets,
  hit testing, and pagination should share the same FreeInkUI list configuration instead of custom touch scaling.

## Heap Baselines (X4 hardware, SD card font)

- A normal resume-into-partial reading session runs at ~85-90KB free / ~49KB maxAlloc by
  the first watermark crossing (Epub metadata + x-locations + resident glyph caches).
  Do not read mid-range heap numbers as session degradation without checking the scenario.
- SD-font section builds cost ~38-50KB at cold start; the 4-style advance-table prewarm
  (~30KB incl. 16KB contiguous scratch) dominates and is skipped below 80KB free.

## Misc Repo Gotchas

- POSIX TZ signs are inverted from ISO 8601 in `TimeStore::applyTimezone()`: `"UTC-1"` means UTC+1.
- `LyraTheme::drawHeader()` does not call `BaseTheme::drawHeader()`, so header changes in the base theme must be duplicated in Lyra if needed.

## Storyteller

- Storyteller serves every cover variant as WebP (or AVIF), whatever `Accept` says, even though its OPDS feed labels thumbnails `image/jpeg`; covers go through `lib/WebPDecoder` (`CROSSINK_OPDS_WEBP`). andre5542/storyteller `fix/opds-jpeg-covers` adds `format=jpeg` (and Accept negotiation); without WebP, covers on the X3/X4 cost about 5 KB of flash.
- Its OPDS lists a book once per format under one `urn:uuid` id, the read-aloud copy titled `<title> (readaloud)`; that EPUB contains the whole narration.
- Fork layout: Storyteller code lives in `src/storyteller/` and `lib/Storyteller/` to keep rebases on CrossInk cheap. Fork-added `OpdsBookBrowserActivity` and `KOReaderAuthActivity` members are defined in `src/storyteller/*Storyteller.cpp`; put new Storyteller-only members there, not in the upstream `.cpp`.

## Fork releases / OTA

- OTA reads `andre5542/crossInk-storyteller` `/releases/latest` (`src/network/OtaUpdater.h`), which skips pre-releases. `.github/workflows/storyteller-firmware.yml` publishes each `main` push as `v<base>.<run number>` with `firmware-x3-x4.bin` / `firmware-x4-classic.bin`; the four-part version is what makes each build compare newer.
- GitHub disables Actions on forks until re-enabled in the repo settings; with them off, pushes create no check suites at all. Workflow dispatch is refused from cloud sessions (403), so a build is started by merging a commit into `main`.

## Simulator heap model

- `simulator` enforces the X3/X4 heap, Wi-Fi/TLS costs and task stacks by default (`src/simulator/DeviceLimits.cpp`, wired by `scripts/simulator_device_limits.py`, which patches the `uxjulia/crossink-simulator` libdep at build time; andre5542/crosspoint-simulator is not what builds use). `CROSSPOINT_SIM_DEVICE_LIMITS=0` turns it off. A `[SIMHEAP] ... failed` line is a device-level OOM; on the 64-bit build confirm pointer-heavy cases with `pio run -e simulator-c3` (32-bit) before fixing. Docs: `docs/simulator-device-limits.md`.
