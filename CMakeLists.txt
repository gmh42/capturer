cmake_minimum_required(VERSION 3.20)
project(capturer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)
find_package(PkgConfig REQUIRED)
pkg_check_modules(GIO QUIET IMPORTED_TARGET gio-2.0)
pkg_check_modules(X11_DAMAGE QUIET IMPORTED_TARGET x11-xcb xcb-damage)
find_package(X11 QUIET)

find_package(Vulkan REQUIRED)
find_library(PIPEWIRE_LIBRARY NAMES pipewire-0.3)
find_path(PIPEWIRE_INCLUDE_DIR NAMES pipewire/pipewire.h PATH_SUFFIXES pipewire-0.3)
find_path(SPA_INCLUDE_DIR NAMES spa/support/plugin.h PATH_SUFFIXES spa-0.2)
option(CAPTURER_ENABLE_X11 "Build X11 MIT-SHM and XDamage capture" ON)
option(CAPTURER_ENABLE_PORTAL "Build portal/PipeWire capture" ON)
set(HAVE_X11 0)
if(CAPTURER_ENABLE_X11 AND X11_FOUND AND X11_Xext_FOUND AND X11_DAMAGE_FOUND)
    set(HAVE_X11 1)
elseif(CAPTURER_ENABLE_X11)
    message(WARNING "X11 capture disabled: X11, Xext, X11-XCB and XCB Damage development files are required")
endif()
set(HAVE_PIPEWIRE 0)
if(CAPTURER_ENABLE_PORTAL AND GIO_FOUND AND PIPEWIRE_LIBRARY AND PIPEWIRE_INCLUDE_DIR AND SPA_INCLUDE_DIR)
    set(HAVE_PIPEWIRE 1)
endif()
message(STATUS "Capture backends: X11=${HAVE_X11}, portal/PipeWire=${HAVE_PIPEWIRE}")

add_library(capturer_core STATIC
    src/capture/pipeline.cpp
    src/gpu/vulkan_runtime.cpp
    src/frame/frame_info.cpp
    src/image_processing/image_processor.cpp
    src/image_processing/tile_difference.cpp
    src/image_processing/vulkan_tile_processor.cpp
)

target_include_directories(capturer_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        /usr/include/libdrm
)
if(PIPEWIRE_INCLUDE_DIR)
    target_include_directories(capturer_core PUBLIC ${PIPEWIRE_INCLUDE_DIR})
endif()
if(SPA_INCLUDE_DIR)
    target_include_directories(capturer_core PUBLIC ${SPA_INCLUDE_DIR})
endif()

target_compile_features(capturer_core PUBLIC cxx_std_20)
target_compile_definitions(capturer_core PUBLIC HAVE_X11=${HAVE_X11} HAVE_PIPEWIRE=${HAVE_PIPEWIRE})

find_program(GLSLANG_VALIDATOR NAMES glslangValidator)
if(GLSLANG_VALIDATOR)
    set(TILE_SHADER_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/shaders/tile_difference.comp)
    set(TILE_SHADER_SPV ${CMAKE_CURRENT_BINARY_DIR}/tile_difference.spv)
    set(TILE_SHADER_CPP ${CMAKE_CURRENT_BINARY_DIR}/tile_difference_spv.cpp)
    add_custom_command(
        OUTPUT ${TILE_SHADER_CPP}
        COMMAND ${GLSLANG_VALIDATOR} -V ${TILE_SHADER_SRC} -o ${TILE_SHADER_SPV}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${TILE_SHADER_SPV} -DOUTPUT=${TILE_SHADER_CPP}
                -DSYMBOL=kTileDifferenceSpirv -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_spirv.cmake
        DEPENDS ${TILE_SHADER_SRC} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_spirv.cmake
        VERBATIM)
    target_sources(capturer_core PRIVATE ${TILE_SHADER_CPP})
    target_compile_definitions(capturer_core PUBLIC CAPTURER_HAS_TILE_SHADER=1)
else()
    message(WARNING "glslangValidator not found: the Vulkan tile processor will refuse all frames")
endif()
target_link_libraries(capturer_core PUBLIC Vulkan::Vulkan)
target_link_libraries(capturer_core PUBLIC drm gbm)

add_executable(capturer_tests
    tests/test_tile_difference.cpp
)

target_link_libraries(capturer_tests PRIVATE capturer_core)

add_executable(capturer_frame_tests
    tests/test_frame_info.cpp
)

target_link_libraries(capturer_frame_tests PRIVATE capturer_core)

add_executable(capturer_processor_tests
    tests/test_image_processor.cpp
)

target_link_libraries(capturer_processor_tests PRIVATE capturer_core)

add_executable(capturer_vulkan_dma_buf_tests
    tests/test_vulkan_dma_buf.cpp
)

target_link_libraries(capturer_vulkan_dma_buf_tests PRIVATE capturer_core)

add_executable(capturer_pipeline_tests
    tests/test_pipeline.cpp
)

target_link_libraries(capturer_pipeline_tests PRIVATE capturer_core)

add_library(capturer_capture_sources STATIC
    src/sample/frame_adapter.cpp
    src/sample/capture_factory.cpp
)
target_link_libraries(capturer_capture_sources PUBLIC capturer_core)
if(BUILD_TESTING)
    add_executable(capturer_capture_source_tests tests/test_capture_source.cpp)
    target_link_libraries(capturer_capture_source_tests PRIVATE capturer_capture_sources)
    add_test(NAME capture_source_tests COMMAND capturer_capture_source_tests)
endif()
if(HAVE_X11)
    target_sources(capturer_capture_sources PRIVATE src/capture/x11_desktop_capture.cpp)
    target_link_libraries(capturer_capture_sources PRIVATE X11::X11 X11::Xext PkgConfig::X11_DAMAGE)
    if(BUILD_TESTING)
        find_program(XVFB_EXECUTABLE Xvfb)
        if(XVFB_EXECUTABLE)
            add_executable(capturer_x11_tests tests/test_x11_capture.cpp)
            target_link_libraries(capturer_x11_tests PRIVATE capturer_capture_sources X11::X11)
            add_test(NAME x11_damage_tests COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_x11_capture_tests.sh
                     ${XVFB_EXECUTABLE} $<TARGET_FILE:capturer_x11_tests>)
            set_tests_properties(x11_damage_tests PROPERTIES TIMEOUT 20)
        endif()
    endif()
endif()
if(HAVE_PIPEWIRE)
    target_sources(capturer_capture_sources PRIVATE src/sample/pipewire_desktop_capture.cpp src/sample/wayland_portal_capture.cpp)
    target_link_libraries(capturer_capture_sources PRIVATE ${PIPEWIRE_LIBRARY} PkgConfig::GIO)
    if(BUILD_TESTING)
        find_program(DBUS_RUN_SESSION dbus-run-session)
        if(DBUS_RUN_SESSION)
            add_executable(capturer_portal_tests tests/test_portal.cpp)
            target_link_libraries(capturer_portal_tests PRIVATE capturer_capture_sources PkgConfig::GIO)
            add_test(NAME portal_tests COMMAND ${DBUS_RUN_SESSION} -- $<TARGET_FILE:capturer_portal_tests>)
            set_tests_properties(portal_tests PROPERTIES TIMEOUT 20)
        endif()
    endif()
endif()

add_executable(capturer_sample src/sample/desktop_capture_sample.cpp)
target_link_libraries(capturer_sample PRIVATE capturer_capture_sources)

pkg_check_modules(SDL2 QUIET IMPORTED_TARGET sdl2)
if(SDL2_FOUND)
    add_executable(capturer_diff_viewer
        src/sample/diff_viewer.cpp
        src/sample/diff_viewer_render.cpp
    )
    target_link_libraries(capturer_diff_viewer PRIVATE capturer_capture_sources PkgConfig::SDL2)

    if(BUILD_TESTING)
        add_executable(capturer_diff_viewer_tests
            tests/test_diff_viewer_render.cpp
            src/sample/diff_viewer_render.cpp
        )
        target_include_directories(capturer_diff_viewer_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_link_libraries(capturer_diff_viewer_tests PRIVATE capturer_core PkgConfig::SDL2)
        add_test(NAME diff_viewer_tests COMMAND capturer_diff_viewer_tests)
    endif()
else()
    message(STATUS "SDL2 development files not found: capturer_diff_viewer will not be built")
endif()

add_executable(capturer_pipewire_benchmark
    src/sample/pipewire_capture_benchmark.cpp
)
target_link_libraries(capturer_pipewire_benchmark PRIVATE capturer_capture_sources)

if(BUILD_TESTING)
    add_test(NAME tile_difference_tests COMMAND capturer_tests)
    add_test(NAME frame_tests COMMAND capturer_frame_tests)
    add_test(NAME processor_tests COMMAND capturer_processor_tests)
    add_test(NAME pipeline_tests COMMAND capturer_pipeline_tests)
    add_test(NAME vulkan_dma_buf_tests COMMAND capturer_vulkan_dma_buf_tests)
    set_tests_properties(vulkan_dma_buf_tests PROPERTIES SKIP_RETURN_CODE 77)
endif()
