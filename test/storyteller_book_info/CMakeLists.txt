add_executable(StorytellerBookInfoTest
  StorytellerBookInfoTest.cpp
  ${REPO_ROOT}/src/storyteller/StorytellerBookInfo.cpp
)
target_include_directories(StorytellerBookInfoTest PRIVATE ${REPO_ROOT}/src)
target_link_libraries(StorytellerBookInfoTest PRIVATE crosspoint_test_common GTest::gtest_main ArduinoJson)
gtest_discover_tests(StorytellerBookInfoTest)
