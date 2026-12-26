cmake_minimum_required(VERSION 3.16)
project(crosspoint_reader_tests C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

include(FetchContent)

FetchContent_Declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG v1.17.0
)

set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

FetchContent_Declare(
  arduinojson
  GIT_REPOSITORY https://github.com/bblanchon/ArduinoJson.git
  GIT_TAG v7.4.3
)
# Defines the INTERFACE target `ArduinoJson` (header-only include dir).
FetchContent_MakeAvailable(arduinojson)

set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")

# lib/OtShaper, the Indic shaping engine, for tests that shape.
file(GLOB OT_SHAPER_SOURCES ${REPO_ROOT}/lib/OtShaper/*.cpp)
set(OT_SHAPER_INCLUDE_DIR ${REPO_ROOT}/lib/OtShaper)

add_library(crosspoint_test_common INTERFACE)
target_include_directories(crosspoint_test_common INTERFACE
  ${REPO_ROOT}
  ${REPO_ROOT}/lib
  # Host-clean compile-time config header used by the image render paths.
  ${REPO_ROOT}/lib/ImageOps/include
  ${REPO_ROOT}/lib/Fnv1a
)
target_compile_options(crosspoint_test_common INTERFACE
  -Wall
  -Wextra
  -pedantic
)

enable_testing()
include(GoogleTest)

# ── Font backend test variants (design D2/D9) ─────────────────────────────
# Native-TTF suites build as two variants: the stb default and a FreeType
# variant compiled with CROSSPOINT_FONT_BACKEND_FT=1. Each backend is
# asserted against its own invariants — no cross-backend metric equality.
set(FREEINK_FT_ROOT "${REPO_ROOT}/freeink-sdk/libs/font/FreeInkFont")
set(FONT_FT_TEST_SOURCES
  "${FREEINK_FT_ROOT}/src/FtFont.cpp"
  "${FREEINK_FT_ROOT}/src/Gsub.cpp"
  "${FREEINK_FT_ROOT}/src/Gpos.cpp"
  "${FREEINK_FT_ROOT}/src/FontAlloc.c"
)
file(GLOB FONT_FT_WRAPPER_SOURCES "${FREEINK_FT_ROOT}/src/freetype/*.c")
list(APPEND FONT_FT_TEST_SOURCES ${FONT_FT_WRAPPER_SOURCES})
set(FONT_FT_TEST_INCLUDES
  "${FREEINK_FT_ROOT}/freetype-config/include"
  "${FREEINK_FT_ROOT}/third_party/freetype/include"
)

# Adds TARGET (stb backend) and TARGET BackendFT (FreeType backend): same
# sources/includes/definitions, the FT variant additionally compiling
# FtFont.cpp + the vendored FreeType amalgam under the backend flag.
function(add_font_backend_tests TARGET)
  cmake_parse_arguments(ARG "" "" "SOURCES;INCLUDES;DEFINITIONS;LIBS" ${ARGN})
  add_executable(${TARGET} ${ARG_SOURCES})
  target_include_directories(${TARGET} PRIVATE ${ARG_INCLUDES})
  target_compile_definitions(${TARGET} PRIVATE ${ARG_DEFINITIONS})
  target_link_libraries(${TARGET} PRIVATE crosspoint_test_common GTest::gtest_main ${ARG_LIBS})
  gtest_discover_tests(${TARGET})

  add_executable(${TARGET}BackendFT ${ARG_SOURCES} ${FONT_FT_TEST_SOURCES})
  target_compile_definitions(${TARGET}BackendFT PRIVATE ${ARG_DEFINITIONS} CROSSPOINT_FONT_BACKEND_FT=1)
  target_include_directories(${TARGET}BackendFT PRIVATE ${ARG_INCLUDES} ${FONT_FT_TEST_INCLUDES})
  target_link_libraries(${TARGET}BackendFT PRIVATE crosspoint_test_common GTest::gtest_main ${ARG_LIBS})
  gtest_discover_tests(${TARGET}BackendFT)
endfunction()

add_subdirectory(ota_json_parser)
add_subdirectory(ota_slots)
add_subdirectory(differential_rounding)
add_subdirectory(scaled_glyph)
add_subdirectory(font_decompressor)
add_subdirectory(hyphenation_eval)
add_subdirectory(utf8_compose)
add_subdirectory(indic_text)
add_subdirectory(ot_shaper)
add_subdirectory(complex_shaper)
add_subdirectory(flash_blob_cache)
add_subdirectory(text_block_display)
add_subdirectory(opds_filename)
add_subdirectory(sleep_frame_hash)
add_subdirectory(reading_stats)
add_subdirectory(url_utils)
add_subdirectory(tap_zones)
add_subdirectory(opds_feed_error)
add_subdirectory(opds_cover)
add_subdirectory(html_to_plain_text)
add_subdirectory(fnv1a)
add_subdirectory(library_text)
add_subdirectory(library_format)
add_subdirectory(library_index_file)
add_subdirectory(library_builder)
add_subdirectory(minibidi_arabic)
add_subdirectory(combining_marks)
add_subdirectory(credential_integrity)
add_subdirectory(xml_parser_utils)
add_subdirectory(token_boundary)
add_subdirectory(tls_heap_guard)
add_subdirectory(web_server_heap_gate)
add_subdirectory(memory_claim_gate)
add_subdirectory(tz_detect_parse)
add_subdirectory(koreader_xpath_resolver)
add_subdirectory(progress_comparison)
add_subdirectory(font_cache_manager)
add_subdirectory(css_parser)
add_subdirectory(section_incremental)
add_subdirectory(dictionary_selection)
add_subdirectory(dictionary_definition_routing)
add_subdirectory(touch_long_press_route)
add_subdirectory(gray_planes)
add_subdirectory(chapter_html_slim_parser)
add_subdirectory(korean_line_breaking)
add_subdirectory(em_dash_line_breaking)
add_subdirectory(ligature_guard)
add_subdirectory(page_link)
add_subdirectory(content_opf_parser)
add_subdirectory(chapter_position)
add_subdirectory(book_metadata_cache)
add_subdirectory(home_button)
add_subdirectory(input_grammar)
add_subdirectory(queued_edge_drain)
add_subdirectory(turn_step_policy)
add_subdirectory(quick_page_capture)
add_subdirectory(button_press_navigation)

add_subdirectory(inflate_stream)
add_subdirectory(chunk_coalescer)
add_subdirectory(inflate_reader)
add_subdirectory(zip_file)
add_subdirectory(zip_file_cache)
add_subdirectory(xtc_parser)
add_subdirectory(fs_helpers)
add_subdirectory(firmware_flasher)
add_subdirectory(http_header)
add_subdirectory(txt_to_html)
add_subdirectory(absolute_grayscale)
add_subdirectory(book_font_loader)
add_subdirectory(sd_card_cache_storage)
add_subdirectory(gif_support)
add_subdirectory(image_cache_replay)

add_subdirectory(bmp_to_bmp)
add_subdirectory(png_to_bmp)
add_subdirectory(jpeg_file_callbacks)
add_subdirectory(cover_image)

add_subdirectory(sd_card_font)
add_subdirectory(psram_image_staging)
add_subdirectory(image_bake)
add_subdirectory(ttf_image_engine)
add_subdirectory(ttf_image_fit)
add_subdirectory(ttf_reader_runtime)
add_subdirectory(progress_manager)
add_subdirectory(style_bits)
add_subdirectory(page_paint)
add_subdirectory(ttf_word_select)
add_subdirectory(chapter_index_engine)
add_subdirectory(log_file_sink)
add_subdirectory(fibp_prefetch_policy)
add_subdirectory(auto_sleep_latch)
add_subdirectory(ttf_resolve_policy)
add_subdirectory(finish_reading_prompt_policy)
add_subdirectory(font_backend)
add_subdirectory(ui_app_handlers)
add_subdirectory(activity_result)
add_subdirectory(sd_font_registry)
add_subdirectory(clipping_preview)
add_subdirectory(invert_regions_merged)
add_subdirectory(clipping_store)
add_subdirectory(glyph_bitmap)
add_subdirectory(bmp_stream_writer)

add_subdirectory(reader_session)
add_subdirectory(plugin_catalog_paging)
add_subdirectory(plugin_event_budget)
add_subdirectory(chunked_reply)
add_subdirectory(font_manifest_reader)
add_subdirectory(plugin_manifest_classification)
add_subdirectory(plugin_picker_layout)
add_subdirectory(protected_paths)
add_subdirectory(ota_version)
add_subdirectory(edge_light_slide)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME ImageOps COMMAND ${CMAKE_COMMAND} -E env "CXX=${CMAKE_CXX_COMPILER}"
  "CXX_COMPILER_ARG1=${CMAKE_CXX_COMPILER_ARG1}"
  ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/image_ops/run_image_ops.py)
add_test(NAME translation_spacing COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_translation_spacing.py)
add_test(NAME TrustedTimeTimezone COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_trusted_time.py)
add_test(NAME RemoteButtonInputIntegration COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_remote_button_input.py)
add_test(NAME SideButtonOrientation COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_side_button_orientation.py)
add_test(NAME confirmation_translations COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_confirmation_translations.py)
add_test(NAME BleLearning COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_ble_learning.py)
add_subdirectory(ble_link_note_title)
add_subdirectory(ble_chapter_build_gate)
add_subdirectory(ble_remote_turn_gate)

add_subdirectory(${REPO_ROOT}/lib/BlePageTurner/test BlePageTurnerTests)

add_test(NAME selection_buttons COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_selection_buttons.py)
add_test(NAME button_remap_release COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_button_remap_release.py)
add_test(NAME xtc_saved_page COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_xtc_saved_page.py)
add_test(NAME epub_saved_page COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_epub_saved_page.py)
add_test(NAME list_viewport COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_list_viewport.py)
add_test(NAME wifi_scan_retry COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_wifi_scan_retry.py)
add_test(NAME clipping_highlight_planes COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_clipping_highlight_planes.py)
add_test(NAME page_prerender_invalidation COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_page_prerender_invalidation.py)
add_test(NAME clipping_selection_text COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_clipping_selection_text.py)

# Performance benchmarks (host, real engine + FreeType). Opt-in so the
# default CI gate stays fast and timing-free.
option(CROSSPOINT_BUILD_BENCH "Build host performance benchmarks" OFF)
if(CROSSPOINT_BUILD_BENCH)
  add_subdirectory(fibp_bench)
  add_subdirectory(hint_mem_bench)
  add_subdirectory(wake_resume_bench)
endif()
add_test(NAME recursive_dictionary COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_recursive_dictionary.py)
add_test(NAME dev_version_stamp COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_dev_version_stamp.py)
# test_dev_manifest_sort.py shipped unregistered in 44960a493 — pinned here.
add_test(NAME dev_manifest_sort COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_dev_manifest_sort.py)
add_test(NAME find_anchor_during_build COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_find_anchor_during_build.py)
