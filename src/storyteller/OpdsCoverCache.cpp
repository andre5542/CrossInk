#include "storyteller/OpdsCoverCache.h"

#if CROSSINK_OPDS_COVERS

#include <HalStorage.h>
#include <JpegToBmpConverter.h>
#include <Logging.h>
#include <Memory.h>
#include <PngToBmpConverter.h>
#if CROSSINK_OPDS_WEBP
#include <WebPDecoder.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "network/HttpDownloader.h"
#include "network/HttpRequestDiagnostics.h"
#include "util/UrlUtils.h"

namespace OpdsCoverCache {
namespace {
constexpr const char* TAG = "COVER";
constexpr const char* DIRECTORY = "/.crosspoint/opds_covers";
constexpr const char* DOWNLOAD_PATH = "/.crosspoint/opds_covers/download.tmp";
// Thumbnails are a few KB; refuse anything that is plainly a full image.
constexpr size_t MAX_THUMBNAIL_BYTES = 256 * 1024;

uint64_t fnv1a64(const std::string& text) {
  uint64_t hash = 14695981039346656037ull;
  for (const unsigned char c : text) {
    hash ^= c;
    hash *= 1099511628211ull;
  }
  return hash;
}

uint32_t readLe32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24); }

[[maybe_unused]] void putLe32(uint8_t* p, const uint32_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
  p[2] = static_cast<uint8_t>(v >> 16);
  p[3] = static_cast<uint8_t>(v >> 24);
}

#if CROSSINK_OPDS_WEBP
// Storyteller serves every cover variant as WebP (its OPDS feed still says
// image/jpeg). Decode at the drawn size, then dither to the 1-bit BMP layout
// the JPEG/PNG converters write: top-down, palette index 0 = black.
bool webpToBmp(FsFile& source, const std::string& cachePath, const int boxWidth, const int boxHeight) {
  const size_t size = source.fileSize();
  if (size == 0 || size > MAX_THUMBNAIL_BYTES) return false;
  const auto data = makeUniqueNoThrow<uint8_t[]>(size);
  if (!data || source.read(data.get(), size) != size) {
    LOG_ERR(TAG, "Cannot read %u-byte WebP", static_cast<unsigned>(size));
    return false;
  }
  WebPDecoderConfig config;
  if (!WebPInitDecoderConfig(&config) || WebPGetFeatures(data.get(), size, &config.input) != VP8_STATUS_OK) {
    return false;
  }
  const int srcW = config.input.width;
  const int srcH = config.input.height;
  if (srcW <= 0 || srcH <= 0) return false;
  // Contain: the whole cover inside the box, aspect kept.
  int width = boxWidth;
  int height = static_cast<int>(static_cast<int64_t>(srcH) * boxWidth / srcW);
  if (height > boxHeight) {
    height = boxHeight;
    width = static_cast<int>(static_cast<int64_t>(srcW) * boxHeight / srcH);
  }
  width = std::max(width, 1);
  height = std::max(height, 1);
  config.options.use_scaling = 1;
  config.options.scaled_width = width;
  config.options.scaled_height = height;
  config.output.colorspace = MODE_RGB;
  if (WebPDecode(data.get(), size, &config) != VP8_STATUS_OK) {
    LOG_ERR(TAG, "WebP decode failed");
    WebPFreeDecBuffer(&config.output);
    return false;
  }
  // Grey levels with a little contrast stretch, as e-ink thumbnails read
  // better slightly punchier; then Atkinson dithering, which keeps small
  // images crisp (it diffuses only 3/4 of the error).
  auto grey = makeUniqueNoThrow<int16_t[]>(static_cast<size_t>(width) * height);
  if (!grey) {
    WebPFreeDecBuffer(&config.output);
    return false;
  }
  const uint8_t* rgb = config.output.u.RGBA.rgba;
  const int rgbStride = config.output.u.RGBA.stride;
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const uint8_t* px = rgb + y * rgbStride + x * 3;
      const int luma = (px[0] * 77 + px[1] * 150 + px[2] * 29) >> 8;
      grey[y * width + x] = static_cast<int16_t>(std::clamp((luma - 128) * 5 / 4 + 128, 0, 255));
    }
  }
  WebPFreeDecBuffer(&config.output);
  const size_t rowBytes = (static_cast<size_t>(width) + 7) / 8;
  const size_t stride = (rowBytes + 3) & ~static_cast<size_t>(3);
  auto pixels = makeUniqueNoThrow<uint8_t[]>(stride * height);
  if (!pixels) return false;
  std::fill_n(pixels.get(), stride * height, 0xFF);  // white (palette 1)
  auto spread = [&](const int x, const int y, const int error) {
    if (x >= 0 && x < width && y < height) grey[y * width + x] = static_cast<int16_t>(grey[y * width + x] + error);
  };
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const int old = grey[y * width + x];
      const bool black = old < 128;
      if (black) pixels[y * stride + x / 8] &= static_cast<uint8_t>(~(0x80 >> (x % 8)));
      const int error = (old - (black ? 0 : 255)) / 8;
      spread(x + 1, y, error);
      spread(x + 2, y, error);
      spread(x - 1, y + 1, error);
      spread(x, y + 1, error);
      spread(x + 1, y + 1, error);
      spread(x, y + 2, error);
    }
  }
  uint8_t header[62] = {'B', 'M'};
  putLe32(header + 2, static_cast<uint32_t>(sizeof(header) + stride * height));
  putLe32(header + 10, sizeof(header));
  putLe32(header + 14, 40);
  putLe32(header + 18, static_cast<uint32_t>(width));
  putLe32(header + 22, static_cast<uint32_t>(-height));  // top-down
  header[26] = 1;                                        // planes
  header[28] = 1;                                        // bits per pixel
  putLe32(header + 34, static_cast<uint32_t>(stride * height));
  header[58] = header[59] = header[60] = 0xFF;  // palette: 0 black, 1 white
  FsFile bmp;
  if (!Storage.openFileForWrite(TAG, cachePath, bmp)) return false;
  const bool ok = bmp.write(header, sizeof(header)) == sizeof(header) &&
                  bmp.write(pixels.get(), stride * height) == stride * height;
  return bmp.close() && ok;
}
#endif  // CROSSINK_OPDS_WEBP

// Replaces the value of `key=` in the query, if present.
void setQueryValue(std::string& url, const char* key, const int value) {
  const size_t query = url.find('?');
  if (query == std::string::npos) return;
  const std::string needle = std::string(key) + "=";
  size_t at = query + 1;
  while (at < url.size()) {
    if (url.compare(at, needle.size(), needle) == 0) {
      const size_t start = at + needle.size();
      const size_t end = url.find_first_of("&#", start);
      url.replace(start, (end == std::string::npos ? url.size() : end) - start, std::to_string(value));
      return;
    }
    const size_t next = url.find('&', at);
    if (next == std::string::npos) return;
    at = next + 1;
  }
}
}  // namespace

std::string pathFor(const std::string& thumbnailUrl, const int width, const int height) {
  // 256 subfolders: FAT finds a name by reading its folder from the start, so
  // a flat folder of thousands of covers would make every lookup slow.
  const unsigned long long hash = fnv1a64(thumbnailUrl);
  char name[96];
  snprintf(name, sizeof(name), "%s/%02x/%016llx_%dx%d.bmp", DIRECTORY, static_cast<unsigned>(hash >> 56), hash, width,
           height);
  return name;
}

std::string sizedUrl(const std::string& thumbnailUrl, const int width, const int height) {
  std::string url = thumbnailUrl;
  setQueryValue(url, "w", width);
  setQueryValue(url, "h", height);
  return url;
}

FetchResult fetch(const std::string& thumbnailUrl, const std::string& cachePath, const int width, const int height,
                  const std::string& username, const std::string& password, const std::string& authorizationOrigin,
                  const std::vector<HttpDownloader::Header>* headers) {
  const size_t slash = cachePath.find_last_of('/');
  if (!Storage.ensureDirectoryExists(DIRECTORY) || slash == std::string::npos ||
      !Storage.ensureDirectoryExists(cachePath.substr(0, slash).c_str())) {
    return FetchResult::FAILED;
  }
  Storage.remove(DOWNLOAD_PATH);
  HttpDownloader::DownloadOptions options;
  options.transport = HttpDownloader::Transport::WOLFSSL;
  options.authorizationOrigin = authorizationOrigin;
#if CROSSINK_OPDS_WEBP
  options.headers = headers;
#else
  // Ask for what this build can decode. The caller's headers (a bearer token)
  // come first; this list is built per cover, a few short strings.
  std::vector<HttpDownloader::Header> withAccept;
  withAccept.reserve((headers ? headers->size() : 0) + 1);
  if (headers) withAccept = *headers;
  withAccept.emplace_back("Accept", "image/jpeg, image/png");
  options.headers = &withAccept;
#endif

  // streamUrl (not downloadToFile) reports the HTTP status, which tells a
  // missing cover from a server that cannot serve covers at all.
  FsFile out;
  if (!Storage.openFileForWrite(TAG, DOWNLOAD_PATH, out)) return FetchResult::FAILED;
  size_t received = 0;
  HttpRequestDiagnostics diagnostics;
  const auto result = HttpDownloader::streamUrl(
      sizedUrl(thumbnailUrl, width, height),
      [&out, &received](const uint8_t* data, const size_t len) {
        received += len;
        return received <= MAX_THUMBNAIL_BYTES && out.write(data, len) == len;
      },
      nullptr, username, password, options, &diagnostics);
  out.close();
  if (result != HttpDownloader::OK) {
    Storage.remove(DOWNLOAD_PATH);
    const int status = diagnostics.status;
    LOG_ERR(TAG, "Thumbnail download failed (%d, HTTP %d): %s", static_cast<int>(result), status,
            UrlUtils::forLog(thumbnailUrl).c_str());
    if (status == 404) return FetchResult::NO_COVER;  // Storyteller links a cover for every book
    // Only a refused sign-in (401, 403) or format (406) repeats for every
    // cover. Anything else (a server error on one image, a timeout) fails
    // this cover alone; the caller stops after several failures in a row.
    return status == 401 || status == 403 || status == 406 ? FetchResult::UNSUPPORTED : FetchResult::FAILED;
  }

  FsFile source;
  if (!Storage.openFileForRead(TAG, DOWNLOAD_PATH, source)) return FetchResult::FAILED;
  uint8_t magic[12] = {};
  const bool haveMagic = source.read(magic, sizeof(magic)) == sizeof(magic);
  const bool isPng = haveMagic && magic[0] == 0x89 && magic[1] == 'P';
  const bool isJpeg = haveMagic && magic[0] == 0xFF && magic[1] == 0xD8;
  const bool isWebp = haveMagic && std::memcmp(magic, "RIFF", 4) == 0 && std::memcmp(magic + 8, "WEBP", 4) == 0;
  source.seekSet(0);
  if (isWebp) {
#if !CROSSINK_OPDS_WEBP
    // Storyteller ignores "Accept" before andre5542/storyteller
    // fix/opds-jpeg-covers and sends WebP; every cover will be the same.
    LOG_INF(TAG, "The server sends WebP covers, which this build cannot show");
    source.close();
    Storage.remove(DOWNLOAD_PATH);
    return FetchResult::UNSUPPORTED;
#else
    const bool converted = webpToBmp(source, cachePath, width, height);
    source.close();
    Storage.remove(DOWNLOAD_PATH);
    if (!converted) {
      LOG_ERR(TAG, "Cannot convert WebP thumbnail %s", UrlUtils::forLog(thumbnailUrl).c_str());
      Storage.remove(cachePath.c_str());
    }
    return converted ? FetchResult::OK : FetchResult::FAILED;
#endif
  }
  if (!isPng && !isJpeg) {
    // AVIF (Storyteller's other variant format) says the server will not send
    // anything else; any other surprise is treated as one bad cover.
    const bool isAvif = haveMagic && std::memcmp(magic + 4, "ftypavi", 7) == 0;
    LOG_INF(TAG, "Unsupported cover format (%02x %02x %02x %02x)", magic[0], magic[1], magic[2], magic[3]);
    source.close();
    Storage.remove(DOWNLOAD_PATH);
    return isAvif ? FetchResult::UNSUPPORTED : FetchResult::FAILED;
  }
  FsFile bmp;
  if (!Storage.openFileForWrite(TAG, cachePath, bmp)) {
    source.close();
    return FetchResult::FAILED;
  }
  // Contain, not crop: the whole cover in the row's 2:3 box.
  const bool converted = isPng ? PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(source, bmp, width, height, true)
                               : JpegToBmpConverter::jpegFileTo1BitBmpStreamWithSize(source, bmp, width, height, true);
  source.close();
  bmp.close();
  Storage.remove(DOWNLOAD_PATH);
  if (!converted) {
    LOG_ERR(TAG, "Cannot convert thumbnail %s", UrlUtils::forLog(thumbnailUrl).c_str());
    Storage.remove(cachePath.c_str());
  }
  return converted ? FetchResult::OK : FetchResult::FAILED;
}

namespace {
std::string coversOffPath(const std::string& serverUrl) {
  char name[64];
  snprintf(name, sizeof(name), "%s/off_%016llx.txt", DIRECTORY, static_cast<unsigned long long>(fnv1a64(serverUrl)));
  return name;
}
}  // namespace

bool coversKnownOff(const std::string& serverUrl) {
  const std::string path = coversOffPath(serverUrl);
  if (!Storage.exists(path.c_str())) return false;
  // "<visits> <reason>": a few bytes, read into a small stack buffer.
  char text[48] = {};
  {
    FsFile file;
    if (!Storage.openFileForRead(TAG, path, file)) return false;
    file.read(reinterpret_cast<uint8_t*>(text), sizeof(text) - 1);
    file.close();
  }
  const unsigned visits = static_cast<unsigned>(strtoul(text, nullptr, 10)) + 1;
  if (visits >= RECHECK_VISITS) {
    LOG_INF(TAG, "Trying covers again after %u visits without them", visits);
    Storage.remove(path.c_str());
    return false;
  }
  const char* space = strchr(text, ' ');
  char updated[48];
  const int length = snprintf(updated, sizeof(updated), "%u %s", visits, space ? space + 1 : "\n");
  FsFile file;
  if (length > 0 && Storage.openFileForWrite(TAG, path, file)) {
    file.write(reinterpret_cast<const uint8_t*>(updated), std::min(static_cast<size_t>(length), sizeof(updated) - 1));
    file.close();
  }
  LOG_INF(TAG, "Lists start without covers (they failed before; trying again in %u visits)",
          static_cast<unsigned>(RECHECK_VISITS - visits));
  return true;
}

void rememberCoversOff(const std::string& serverUrl, const char* reason) {
  if (!Storage.ensureDirectoryExists(DIRECTORY)) return;
  char text[48];
  const int length = snprintf(text, sizeof(text), "0 %s\n", reason);
  FsFile file;
  if (length <= 0 || !Storage.openFileForWrite(TAG, coversOffPath(serverUrl), file)) {
    LOG_ERR(TAG, "Cannot remember that covers are off");
    return;
  }
  file.write(reinterpret_cast<const uint8_t*>(text), std::min(static_cast<size_t>(length), sizeof(text) - 1));
  file.close();
}

bool loadBw1(const std::string& cachePath, uint8_t* out, const size_t capacity, uint16_t& width, uint16_t& height) {
  FsFile file;
  if (!Storage.openFileForRead(TAG, cachePath, file)) return false;
  uint8_t header[62];
  bool ok = file.read(header, sizeof(header)) == sizeof(header) && header[0] == 'B' && header[1] == 'M';
  const uint32_t pixelOffset = ok ? readLe32(header + 10) : 0;
  const int32_t w = ok ? static_cast<int32_t>(readLe32(header + 18)) : 0;
  const int32_t h = ok ? static_cast<int32_t>(readLe32(header + 22)) : 0;
  const uint16_t bits = ok ? static_cast<uint16_t>(header[28] | (header[29] << 8)) : 0;
  const bool topDown = h < 0;
  const int32_t rows = topDown ? -h : h;
  const size_t rowBytes = (static_cast<size_t>(w) + 7) / 8;
  const size_t stride = (rowBytes + 3) & ~static_cast<size_t>(3);
  ok = ok && bits == 1 && w > 0 && rows > 0 && w <= 0xFFFF && rows <= 0xFFFF && rowBytes * rows <= capacity &&
       stride <= 64;
  // Palette entry 0 decides which bit value is dark.
  const bool zeroIsDark = ok && header[54] + header[55] + header[56] < 3 * 128;
  uint8_t row[64];
  for (int32_t y = 0; ok && y < rows; ++y) {
    ok = file.seekSet(pixelOffset + static_cast<size_t>(y) * stride) && file.read(row, stride) == stride;
    const int32_t outY = topDown ? y : rows - 1 - y;
    for (size_t x = 0; ok && x < rowBytes; ++x) {
      out[static_cast<size_t>(outY) * rowBytes + x] = zeroIsDark ? static_cast<uint8_t>(~row[x]) : row[x];
    }
    // Clear the padding bits past the right edge so they never plot.
    if (ok && (w % 8) != 0) out[static_cast<size_t>(outY) * rowBytes + rowBytes - 1] &= 0xFF << (8 - w % 8);
  }
  file.close();
  if (!ok) {
    LOG_ERR(TAG, "Unreadable cover %s", cachePath.c_str());
    return false;
  }
  width = static_cast<uint16_t>(w);
  height = static_cast<uint16_t>(rows);
  return true;
}

}  // namespace OpdsCoverCache

#endif  // CROSSINK_OPDS_COVERS
