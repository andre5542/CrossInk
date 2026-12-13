#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "network/HttpDownloader.h"

/**
 * Small catalog covers for OPDS book lists (CROSSINK_OPDS_COVERS builds).
 *
 * A cover is fetched once from the entry's thumbnail link, converted to a
 * 1-bit BMP at row size, and kept under /.crosspoint/opds_covers/ keyed by the
 * thumbnail URL (Storyteller's carries a version, so a changed cover gets a
 * new file). Lists then load the BMP into a BW1 buffer, about 300 bytes each.
 */
namespace OpdsCoverCache {

// Cache file for this thumbnail at this size.
std::string pathFor(const std::string& thumbnailUrl, int width, int height);

// Rewrites Storyteller-style "w=" / "h=" query values so the server sends a
// thumbnail at roughly the size drawn instead of a full-size cover.
std::string sizedUrl(const std::string& thumbnailUrl, int width, int height);

enum class FetchResult : uint8_t {
  OK,
  NO_COVER,     // 404: this book has no cover
  FAILED,       // this cover: network error, bad image, card full
  UNSUPPORTED,  // every cover will fail: sign-in refused (401/403), 406, or a
                // format this build cannot decode (WebP without CROSSINK_OPDS_WEBP)
};

// Downloads `thumbnailUrl` and stores it as a 1-bit BMP at `cachePath`.
// Builds without a WebP decoder ask for JPEG or PNG ("Accept"), which
// Storyteller honours from andre5542/storyteller fix/opds-jpeg-covers on.
FetchResult fetch(const std::string& thumbnailUrl, const std::string& cachePath, int width, int height,
                  const std::string& username, const std::string& password, const std::string& authorizationOrigin,
                  const std::vector<HttpDownloader::Header>* headers = nullptr);

// Reads a 1-bit BMP into `out` as FreeInkUI BW1 rows (MSB first, set bit =
// ink). `capacity` bounds the bytes written; width/height receive the size.
bool loadBw1(const std::string& cachePath, uint8_t* out, size_t capacity, uint16_t& width, uint16_t& height);

// Covers that failed on an earlier visit to this server (a format this build
// cannot show, a refused sign-in, or repeated failures) are remembered on the
// card, so the next lists start without the cover column instead of drawing
// it and taking it away a second later. Each call counts a visit; after
// RECHECK_VISITS visits it forgets, and that visit tries covers again.
constexpr uint8_t RECHECK_VISITS = 10;
bool coversKnownOff(const std::string& serverUrl);
void rememberCoversOff(const std::string& serverUrl, const char* reason);

}  // namespace OpdsCoverCache
