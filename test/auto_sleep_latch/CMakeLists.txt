add_executable(AutoSleepLatchTest
  AutoSleepLatchTest.cpp
)

target_include_directories(AutoSleepLatchTest PRIVATE
  ${REPO_ROOT}/src
)

target_link_libraries(AutoSleepLatchTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(AutoSleepLatchTest)
