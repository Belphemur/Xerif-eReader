add_executable(OpdsCoverTest
  ImageFormatSniffTest.cpp
  DetailsCoverPolicyTest.cpp
)

target_include_directories(OpdsCoverTest PRIVATE
  ${REPO_ROOT}/lib/Epub
  ${REPO_ROOT}/src
)

target_link_libraries(OpdsCoverTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(OpdsCoverTest)
