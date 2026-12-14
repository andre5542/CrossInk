#include <gtest/gtest.h>

#include <string>

#include "storyteller/StorytellerBookInfo.h"

namespace {

using StorytellerBookInfo::Info;

// Parses `json` through the same filter the reader uses.
Info read(const char* json) {
  JsonDocument filter;
  StorytellerBookInfo::buildFilter(filter);
  JsonDocument doc;
  EXPECT_FALSE(deserializeJson(doc, json, DeserializationOption::Filter(filter)));
  Info info;
  StorytellerBookInfo::fill(doc.as<JsonVariantConst>(), info);
  return info;
}

TEST(StorytellerBookInfoTest, ReadsTheFactsOfAFullRecord) {
  const Info info = read(R"({
    "uuid": "fab7ab79-16a1-598d-88ac-f282683c5add", "title": "Dune", "language": "en",
    "publicationDate": "1965-08-01", "pageCount": 600,
    "series": [{"name": "Dune", "position": 1, "featured": 1}, {"name": "Other", "position": 3}],
    "collections": [{"name": "Favourites", "description": null}, {"name": "Book club"}],
    "tags": [{"name": "classic"}, {"name": "space"}],
    "status": {"uuid": "x", "name": "Reading", "label": "Reading"},
    "position": {"locator": {"href": "a.xhtml", "locations": {"progression": 0.5, "totalProgression": 0.426}}},
    "ebook": {"fileSize": 2202009, "pageCount": 612, "manifest": {"item1": {"href": "a.xhtml"}}},
    "readaloud": {"fileSize": 400000000}
  })");
  EXPECT_EQ(info.fileSizeBytes, 2202009u);
  EXPECT_EQ(info.pageCount, 612);  // the ebook's own count wins
  EXPECT_EQ(info.year, 1965);
  EXPECT_EQ(info.percent, 43);
  EXPECT_STREQ(info.status, "Reading");
  EXPECT_STREQ(info.series, "Dune #1");
  EXPECT_STREQ(info.collections, "Favourites, Book club");
  EXPECT_STREQ(info.language, "en");
  EXPECT_STREQ(info.tags, "classic, space");
  EXPECT_FALSE(StorytellerBookInfo::empty(info));
}

TEST(StorytellerBookInfoTest, LeavesMissingFactsEmpty) {
  // A read-aloud-only book: no ebook, no status or position for this user.
  const Info info = read(R"({"title": "Only narrated", "ebook": null, "readaloud": {"fileSize": 9000000},
                             "status": null, "position": null, "series": [], "collections": [], "tags": []})");
  EXPECT_EQ(info.fileSizeBytes, 0u);
  EXPECT_EQ(info.pageCount, 0);
  EXPECT_EQ(info.percent, -1);
  EXPECT_STREQ(info.status, "");
  EXPECT_STREQ(info.series, "");
  EXPECT_TRUE(StorytellerBookInfo::empty(info));
}

TEST(StorytellerBookInfoTest, KeepsAFractionalSeriesNumberAndTheBookPageCount) {
  const Info info =
      read(R"({"pageCount": 250, "series": [{"name": "Discworld", "position": 2.5}], "ebook": {"fileSize": 1}})");
  EXPECT_STREQ(info.series, "Discworld #2.5");
  EXPECT_EQ(info.pageCount, 250);
}

TEST(StorytellerBookInfoTest, CutsLongListsAtACharacterBoundary) {
  std::string json = R"({"collections": [)";
  for (int i = 0; i < 20; ++i)
    json += std::string(i ? "," : "") + R"({"name": "Collection éàü number )" + std::to_string(i) + R"("})";
  json += "]}";
  const Info info = read(json.c_str());
  const std::string collections = info.collections;
  EXPECT_LT(collections.size(), sizeof(info.collections));
  EXPECT_EQ(collections.rfind("Collection éàü number 0, ", 0), 0u);
  // The last byte is never the first half of a two-byte character.
  const auto last = static_cast<unsigned char>(collections.back());
  EXPECT_NE(last & 0xE0, 0xC0);
}

TEST(StorytellerBookInfoTest, IgnoresAPositionOutOfRange) {
  const Info info = read(R"({"position": {"locator": {"locations": {"totalProgression": 3.5}}}})");
  EXPECT_EQ(info.percent, -1);
}

TEST(StorytellerBookInfoTest, TakesTheUuidFromAnOpdsEntryId) {
  char uuid[37];
  ASSERT_TRUE(StorytellerBookInfo::uuidFromEntryId("urn:uuid:fab7ab79-16a1-598d-88ac-f282683c5add", uuid));
  EXPECT_STREQ(uuid, "fab7ab79-16a1-598d-88ac-f282683c5add");
  EXPECT_FALSE(StorytellerBookInfo::uuidFromEntryId("urn:storyteller:all", uuid));
  EXPECT_FALSE(StorytellerBookInfo::uuidFromEntryId("urn:uuid:fab7ab79-16a1-598d-88ac-f282683c5adz", uuid));
  EXPECT_FALSE(StorytellerBookInfo::uuidFromEntryId("urn:uuid:fab7ab7916a1598d88acf282683c5add0000", uuid));
}

}  // namespace
