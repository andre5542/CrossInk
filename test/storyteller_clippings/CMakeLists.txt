add_executable(StorytellerClippingIdsTest
  StorytellerClippingIdsTest.cpp
  ${REPO_ROOT}/src/storyteller/StorytellerClippingIds.cpp
)
target_include_directories(StorytellerClippingIdsTest PRIVATE ${REPO_ROOT}/src)
target_link_libraries(StorytellerClippingIdsTest PRIVATE crosspoint_test_common GTest::gtest_main)
gtest_discover_tests(StorytellerClippingIdsTest)
