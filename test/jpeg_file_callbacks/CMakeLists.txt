add_executable(JpegFileCallbacksTest
  JpegFileCallbacksTest.cpp
  ${REPO_ROOT}/lib/Epub/Epub/converters/JpegFileSource.cpp
  ${REPO_ROOT}/test/ttf_image_engine/stubs/Stubs.cpp
  # Host build of the vendored JPEGDEC (host-only TU; empty under ARDUINO).
  ${REPO_ROOT}/freeink-sdk/libs/book/FreeInkBook/src/vendor/jpegdec_impl.cpp
)

target_include_directories(JpegFileCallbacksTest PRIVATE
  # stubs/ first: HalStorage/HalFile/Logging/Arduino resolve to the host fakes
  ${REPO_ROOT}/test/ttf_image_engine/stubs
  ${REPO_ROOT}/test/bmp_stream_writer/stubs
  ${REPO_ROOT}/lib/Epub
  ${REPO_ROOT}/lib/Epub/Epub/converters
  ${REPO_ROOT}/lib/ImageBake
  ${REPO_ROOT}/lib/Memory
  ${REPO_ROOT}/freeink-sdk/libs/book/FreeInkBook/third_party/jpegdec/src
)

target_compile_definitions(JpegFileCallbacksTest PRIVATE
  HOST_TEST=1
  # JPEGDEC selects its stdlib header branch on __LINUX__; define it for the
  # whole target so the test, JpegFileSource and jpegdec_impl.cpp agree.
  $<$<PLATFORM_ID:Linux>:__LINUX__>
)

target_link_libraries(JpegFileCallbacksTest PRIVATE
  crosspoint_test_common
  GTest::gtest_main
)

gtest_discover_tests(JpegFileCallbacksTest)
