cmake_minimum_required(VERSION 3.20)

# CMake initializes Apple deployment defaults during the first project() call.
# Explicit settings and toolchains retain ownership of their target platform.
if (CMAKE_HOST_APPLE AND (NOT CMAKE_SYSTEM_NAME OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        AND NOT CMAKE_TOOLCHAIN_FILE AND "$ENV{CMAKE_TOOLCHAIN_FILE}" STREQUAL ""
        AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET AND "$ENV{MACOSX_DEPLOYMENT_TARGET}" STREQUAL "")
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS deployment target")
endif ()

project(alpha_video VERSION 0.1.0 LANGUAGES NONE)

# Keep ISO C++20 mode so GCC does not define `linux` as a macro (colliding with huxerui::linux).
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include("${CMAKE_CURRENT_SOURCE_DIR}/HuxerUIProject.cmake")

file(GLOB_RECURSE LIBRARY_SOURCE_FILES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cc"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cxx"
)
if (ANDROID)
    file(GLOB_RECURSE LIBRARY_ANDROID_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/android/src/main/cpp/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/android/src/main/cpp/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/android/src/main/cpp/*.cxx"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_ANDROID_SOURCE_FILES})
endif ()
if (WIN32)
    file(GLOB_RECURSE LIBRARY_WINDOWS_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/src/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/src/*.cxx"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_WINDOWS_SOURCE_FILES})
endif ()
if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    file(GLOB_RECURSE LIBRARY_LINUX_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/linux/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/linux/src/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/linux/src/*.cxx"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_LINUX_SOURCE_FILES})
endif ()
if (APPLE AND NOT IOS)
    file(GLOB_RECURSE LIBRARY_MACOS_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/src/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/src/*.cxx"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/macos/src/*.mm"
    )
    set_source_files_properties(${LIBRARY_MACOS_SOURCE_FILES} PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_MACOS_SOURCE_FILES})
elseif (IOS)
    file(GLOB_RECURSE LIBRARY_IOS_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/ios/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/ios/src/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/ios/src/*.cxx"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/ios/src/*.mm"
    )
    set_source_files_properties(${LIBRARY_IOS_SOURCE_FILES} PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_IOS_SOURCE_FILES})
endif ()
if (EMSCRIPTEN)
    file(GLOB_RECURSE LIBRARY_WEB_SOURCE_FILES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/web/src/*.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/web/src/*.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/web/src/*.cxx"
    )
    list(APPEND LIBRARY_SOURCE_FILES ${LIBRARY_WEB_SOURCE_FILES})
endif ()

huxerui_add_library(huxerui_alphavideo
        SOURCES
            ${LIBRARY_SOURCE_FILES}
        PUBLIC_INCLUDES
            "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
            "$<INSTALL_INTERFACE:include>"
)

add_library(HuxerUI::AlphaVideo ALIAS huxerui_alphavideo)

huxerui_add_resources(huxerui_alphavideo
        ROOT resources
        NAMESPACE huxerui_alphavideo
)

set(ALPHAVIDEO_LIB_MEDIA_SOURCE_DIR "" CACHE PATH "Optional local Lib-Media source checkout")
if (TARGET HuxerUI::Media)
    huxerui_use_library(huxerui_alphavideo PUBLIC TARGET HuxerUI::Media)
elseif (ALPHAVIDEO_LIB_MEDIA_SOURCE_DIR)
    huxerui_use_library(huxerui_alphavideo PUBLIC
            TARGET HuxerUI::Media
            PATH "${ALPHAVIDEO_LIB_MEDIA_SOURCE_DIR}"
    )
elseif (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../Lib-Media/CMakeLists.txt")
    huxerui_use_library(huxerui_alphavideo PUBLIC
            TARGET HuxerUI::Media
            PATH "${CMAKE_CURRENT_SOURCE_DIR}/../Lib-Media"
    )
else ()
    huxerui_use_library(huxerui_alphavideo PUBLIC
            TARGET HuxerUI::Media
            URL "https://github.com/HuxerUI/Lib-Media.git"
            COMMIT "331d4ca0931e06fbe393d073ac0443c199838a7e"
    )
endif ()

if (HUXERUI_LIBRARY_GRAPH_ONLY)
    return()
endif ()

target_compile_features(huxerui_alphavideo PUBLIC cxx_std_20)
target_include_directories(huxerui_alphavideo PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
if (MSVC)
    target_compile_options(huxerui_alphavideo PUBLIC "$<$<COMPILE_LANGUAGE:CXX>:/utf-8>")
endif ()

if (WIN32)
    target_compile_definitions(huxerui_alphavideo PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(huxerui_alphavideo PRIVATE d3d11 dxgi)
endif ()

if (APPLE)
    target_link_libraries(huxerui_alphavideo PRIVATE
            "-framework Metal"
            "-framework CoreVideo"
            "-framework CoreFoundation"
    )
endif ()

if (ANDROID)
    target_link_libraries(huxerui_alphavideo PRIVATE EGL GLESv3 android)
endif ()

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(ALPHAVIDEO_GTK REQUIRED IMPORTED_TARGET "gtk4>=4.14")
    target_link_libraries(huxerui_alphavideo PRIVATE PkgConfig::ALPHAVIDEO_GTK)
endif ()

if (EMSCRIPTEN)
    set_property(TARGET huxerui_alphavideo APPEND PROPERTY INTERFACE_LINK_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/web/alpha_compositor.js")
    target_link_options(huxerui_alphavideo INTERFACE
            "SHELL:--pre-js \"${CMAKE_CURRENT_SOURCE_DIR}/platform/web/alpha_compositor.js\""
            "--bind"
    )
endif ()

set(HUXERUI_ALPHAVIDEO_DEFAULT_TESTS OFF)
if (NOT CMAKE_CROSSCOMPILING AND CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(HUXERUI_ALPHAVIDEO_DEFAULT_TESTS ON)
endif ()
option(HUXERUI_ALPHAVIDEO_BUILD_TESTS "Build AlphaVideo unit, GPU, and UI test suites" ${HUXERUI_ALPHAVIDEO_DEFAULT_TESTS})

if (HUXERUI_ALPHAVIDEO_BUILD_TESTS)
    enable_testing()

    if (TARGET HuxerUI::huxerui_static)
        set(ALPHAVIDEO_TEST_FRAMEWORK HuxerUI::huxerui_static)
    else ()
        set(ALPHAVIDEO_TEST_FRAMEWORK HuxerUI::huxerui)
    endif ()

    if (NOT TARGET HuxerUI::testing)
        if (HUXERUI_HOME)
            find_package(HuxerUI CONFIG QUIET COMPONENTS testing
                    PATHS "${HUXERUI_HOME}"
                    NO_DEFAULT_PATH
                    NO_CMAKE_FIND_ROOT_PATH
            )
        else ()
            find_package(HuxerUI CONFIG QUIET COMPONENTS testing)
        endif ()
    endif ()

    add_executable(alphavideo_unit_tests
            tests/test_metadata_and_compositor.cpp
    )
    target_compile_features(alphavideo_unit_tests PRIVATE cxx_std_20)
    target_include_directories(alphavideo_unit_tests PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    )
    target_link_libraries(alphavideo_unit_tests PRIVATE HuxerUI::AlphaVideo ${ALPHAVIDEO_TEST_FRAMEWORK})
    add_test(NAME alphavideo_unit_tests COMMAND alphavideo_unit_tests)

    add_executable(alphavideo_packer_e2e_tests
            tests/test_packer_e2e.cpp
            examples/packer/src/packer_core.cpp
    )
    target_compile_features(alphavideo_packer_e2e_tests PRIVATE cxx_std_20)
    target_include_directories(alphavideo_packer_e2e_tests PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_SOURCE_DIR}/examples/packer/src"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests"
    )
    target_link_libraries(alphavideo_packer_e2e_tests PRIVATE HuxerUI::AlphaVideo ${ALPHAVIDEO_TEST_FRAMEWORK})
    add_test(NAME alphavideo_packer_e2e_tests COMMAND alphavideo_packer_e2e_tests)

    if (TARGET HuxerUI::testing)
        add_executable(alphavideo_ui_tests
                tests/test_controller_and_ui.cpp
        )
        target_compile_features(alphavideo_ui_tests PRIVATE cxx_std_20)
        target_include_directories(alphavideo_ui_tests PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/src"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests"
        )
        target_link_libraries(alphavideo_ui_tests PRIVATE
                HuxerUI::AlphaVideo
                HuxerUI::testing
        )
        add_test(NAME alphavideo_ui_tests COMMAND alphavideo_ui_tests)
    endif ()

    if (WIN32)
        add_executable(alphavideo_windows_gpu_tests
                tests/test_windows_gpu.cpp
        )
        target_compile_features(alphavideo_windows_gpu_tests PRIVATE cxx_std_20)
        target_include_directories(alphavideo_windows_gpu_tests PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/src"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests"
        )
        target_compile_definitions(alphavideo_windows_gpu_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(alphavideo_windows_gpu_tests PRIVATE
                HuxerUI::AlphaVideo
                ${ALPHAVIDEO_TEST_FRAMEWORK}
                d3d11
                dxgi
        )
        add_test(NAME alphavideo_windows_gpu_tests COMMAND alphavideo_windows_gpu_tests)
    endif ()
endif ()
