#include <gtest/gtest.h>

#include <string>

#include "storyteller/StorytellerClippingIds.h"

namespace {
using StorytellerClippings::spineIndexFromReference;
using StorytellerClippings::syncIdFromUuid;
using StorytellerClippings::uuidFromSyncId;

TEST(StorytellerClippingIdsTest, TurnsARandomIdIntoAUuidAndBack) {
  char uuid[37];
  ASSERT_TRUE(uuidFromSyncId("0123456789abcdef0123456789abcdef", uuid));
  EXPECT_STREQ(uuid, "01234567-89ab-cdef-0123-456789abcdef");
  std::string id;
  ASSERT_TRUE(syncIdFromUuid(uuid, id));
  EXPECT_EQ(id, "0123456789abcdef0123456789abcdef");
}

TEST(StorytellerClippingIdsTest, KeepsAnOlderShortIdExact) {
  char uuid[37];
  ASSERT_TRUE(uuidFromSyncId("89abcdef01234567", uuid));
  EXPECT_STREQ(uuid, "00000000-0000-0000-89ab-cdef01234567");
  std::string id;
  ASSERT_TRUE(syncIdFromUuid(uuid, id));
  EXPECT_EQ(id, "89abcdef01234567");
}

TEST(StorytellerClippingIdsTest, RefusesIdsThatAreNotHex) {
  char uuid[37];
  EXPECT_FALSE(uuidFromSyncId("", uuid));
  EXPECT_FALSE(uuidFromSyncId("0123456789abcdef0123456789abcdeX", uuid));
  EXPECT_FALSE(uuidFromSyncId("0123456789ABCDEF0123456789ABCDEF", uuid));
  EXPECT_FALSE(uuidFromSyncId("0123456789abcdef0", uuid));
}

TEST(StorytellerClippingIdsTest, ReadsAnotherDevicesUuidInLowerCase) {
  std::string id;
  ASSERT_TRUE(syncIdFromUuid("6F1C1F0E-3A3C-4C55-9A59-0D7C1E1F0A11", id));
  EXPECT_EQ(id, "6f1c1f0e3a3c4c559a590d7c1e1f0a11");
  EXPECT_FALSE(syncIdFromUuid("6f1c1f0e3a3c4c559a590d7c1e1f0a11", id));
  EXPECT_FALSE(syncIdFromUuid("6f1c1f0e-3a3c-4c55-9a59-0d7c1e1f0a1g", id));
  EXPECT_FALSE(syncIdFromUuid("6f1c1f0e+3a3c-4c55-9a59-0d7c1e1f0a11", id));
}

TEST(StorytellerClippingIdsTest, FindsTheChapterInACrengineReference) {
  EXPECT_EQ(spineIndexFromReference("#crengine(/body[1]/DocFragment[3]/body[1]/p[2]/text()[1].14)"), 2);
  EXPECT_EQ(spineIndexFromReference("OEBPS/ch1.xhtml#crengine(/body/DocFragment[1]/body/p/text().0)"), 0);
  EXPECT_EQ(spineIndexFromReference("#crengine(/body[1]/DocFragment[12]/body[1])"), 11);
}

TEST(StorytellerClippingIdsTest, IgnoresReferencesWithoutAChapter) {
  EXPECT_EQ(spineIndexFromReference("OEBPS/ch1.xhtml#char=120"), -1);
  EXPECT_EQ(spineIndexFromReference("#epubcfi(/6/4!/4/2/1:0)"), -1);
  EXPECT_EQ(spineIndexFromReference("#crengine(/body[1]/DocFragment[0]/body[1])"), -1);
  EXPECT_EQ(spineIndexFromReference("#crengine(/body[1]/DocFragment[x]/body[1])"), -1);
  EXPECT_EQ(spineIndexFromReference("#crengine(/body[1]/DocFragment[99999999]/body[1])"), -1);
  EXPECT_EQ(spineIndexFromReference("DocFragment[3]"), -1);
}
}  // namespace
