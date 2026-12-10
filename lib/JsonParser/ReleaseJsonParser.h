#pragma once

#include <cstddef>
#include <cstdint>

#include "StreamingJsonParser.h"

class ReleaseJsonParser {
 public:
  using AssetMatcher = bool (*)(const char* assetName);
  // Returns >0 when candidateTag is newer than currentTag.
  using TagComparator = int (*)(const char* candidateTag, const char* currentTag);

  // A body may be one release object (/releases/latest) or a list of them
  // (/releases?per_page=N). For a list, the result is the release with the
  // highest tag (by tagComparator) that has a matching firmware asset; GitHub
  // does not order that list by version. Without a comparator the first
  // release with firmware wins.
  explicit ReleaseJsonParser(AssetMatcher assetMatcher = nullptr, TagComparator tagComparator = nullptr);

  ReleaseJsonParser(const ReleaseJsonParser&) = delete;
  ReleaseJsonParser& operator=(const ReleaseJsonParser&) = delete;

  void reset();
  void feed(const char* data, size_t len);

  bool foundTag() const;
  bool foundFirmware() const;
  const char* getTagName() const;
  const char* getFirmwareUrl() const;
  size_t getFirmwareSize() const;
  const char* getFirmwareSha256() const;

 private:
  enum class Position : uint8_t {
    TOP_LEVEL,
    IN_ASSETS_ARRAY,
    IN_ASSET_OBJECT,
  };

  enum class LastKey : uint8_t {
    NONE,
    TAG_NAME,
    ASSETS,
    ASSET_NAME,
    ASSET_URL,
    ASSET_SIZE,
    ASSET_SHA256,
    ASSET_DIGEST,
  };

  static void sOnKey(void* ctx, const char* key, size_t len);
  static void sOnString(void* ctx, const char* value, size_t len);
  static void sOnNumber(void* ctx, const char* value, size_t len);
  static void sOnBool(void* ctx, bool value);
  static void sOnNull(void* ctx);
  static void sOnObjectStart(void* ctx);
  static void sOnObjectEnd(void* ctx);
  static void sOnArrayStart(void* ctx);
  static void sOnArrayEnd(void* ctx);

  void commitAsset();
  void beginRelease();
  void commitRelease();

  StreamingJsonParser parser;
  AssetMatcher assetMatcher;
  TagComparator tagComparator;

  Position position;
  LastKey lastKey;
  uint8_t depth;
  uint8_t assetDepth;

  char tagName[32];
  char firmwareUrl[512];
  char firmwareSha256[65];
  size_t firmwareSize;
  bool tagFound;
  bool rootListSeen;
  bool firmwareFound;

  // The release being parsed; committed into the fields above at its end.
  char releaseTag[32];
  char releaseFirmwareUrl[512];
  char releaseFirmwareSha256[65];
  size_t releaseFirmwareSize;
  bool releaseTagFound;
  bool releaseFirmwareFound;

  char currentAssetName[96];
  char currentAssetUrl[512];
  char currentAssetSha256[65];
  size_t currentAssetSize;
};
