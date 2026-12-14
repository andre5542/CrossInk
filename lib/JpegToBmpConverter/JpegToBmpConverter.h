#pragma once

#include <HalStorage.h>

#include <cstddef>

#include "../GfxRenderer/ImageToneProfile.h"

class Print;
struct JpegThumbnailTarget {
  Print& output;
  int width;
  int height;
};

class JpegToBmpConverter {
  static bool jpegFileToBmpStreamInternal(FsFile& jpegFile, Print& bmpOut, int targetWidth, int targetHeight,
                                          bool oneBit, bool crop = true, bool adaptiveContain = false,
                                          ImageToneProfile toneProfile = ImageToneProfile::Legacy,
                                          const JpegThumbnailTarget* second = nullptr, size_t minFreeHeap = 0);

 public:
  // Free heap a small thumbnail (a catalog cover of about 120x180) needs before
  // decoding: the JPEG decoder (about 18 KB in one block) and its row buffers
  // (a few KB), plus room for Wi-Fi and the render task while it runs. The
  // default gate (52 KB) is sized for full-screen covers.
  static constexpr size_t SMALL_THUMBNAIL_MIN_FREE_HEAP = 32 * 1024;

  static bool jpegFileToThumbnailPair(FsFile& jpegFile, const JpegThumbnailTarget& first,
                                      const JpegThumbnailTarget& second);
  static bool jpegFileToBmpStream(FsFile& jpegFile, Print& bmpOut, bool crop = true,
                                  ImageToneProfile toneProfile = ImageToneProfile::Legacy);
  // Convert with custom target size (for thumbnails)
  // Convert to 1-bit BMP (black and white only, no grays) for fast home screen rendering
  static bool jpegFileTo1BitBmpStreamWithSize(FsFile& jpegFile, Print& bmpOut, int targetMaxWidth, int targetMaxHeight,
                                              bool adaptiveContain = false, size_t minFreeHeap = 0);
};
