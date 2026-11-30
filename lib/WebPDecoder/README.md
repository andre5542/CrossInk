# WebPDecoder

The decoder half of [libwebp](https://github.com/webmproject/libwebp) 1.6.0
(tag `v1.6.0`, commit 4fa2191), copied unmodified: the files of its
`libwebpdecoder` make target (`DEC_OBJS`, `DSP_DEC_OBJS`, `UTILS_DEC_OBJS` in
`makefile.unix`), without the SSE/NEON/MIPS variants that never build for
ESP32, plus the headers they include. `src/webp/config.h` is CrossInk's own: with
`HAVE_CONFIG_H` defined and no `WEBP_HAVE_*`, every SIMD path stays off, which
also keeps the x86 simulator on the plain C code the device runs. BSD-3-Clause; see `LICENSE` and `PATENTS`.

CrossInk uses it for Storyteller catalog covers, which the server only serves
as WebP. Builds that never call it (CROSSINK_OPDS_COVERS off) link none of it.

To update: copy the same file list from a newer tag and adjust the version above.
