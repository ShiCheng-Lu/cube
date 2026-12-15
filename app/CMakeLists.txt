# Cross-platform build (Linux / Raspberry Pi, Windows, macOS).
# Build commands for each platform are in README.md.
#
#   cmake -S . -B outputs/build
#   cmake --build outputs/build --config Release
#
# The executable lands in outputs/<config>/ (e.g. outputs/release/cube),
# with compiled shaders in outputs/<config>/shaders/.

cmake_minimum_required(VERSION 3.22)
project(cube LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)   # for clangd / VS Code IntelliSense

if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# ---- Dependencies -----------------------------------------------------------
# Vulkan: from the system on Linux (libvulkan-dev), from the Vulkan SDK on
# Windows/macOS (sets VULKAN_SDK, which FindVulkan uses).
find_package(Vulkan REQUIRED)

# GLFW and GLM: use the system's copy if there is one (Linux packages),
# otherwise download and build them (Windows/macOS need nothing installed).
include(FetchContent)

find_package(glfw3 3.3 QUIET)
if(NOT glfw3_FOUND)
    message(STATUS "GLFW not found on the system; fetching it")
    set(GLFW_BUILD_DOCS     OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(GLFW_INSTALL        OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(glfw
        GIT_REPOSITORY https://github.com/glfw/glfw.git
        GIT_TAG        3.4
        GIT_SHALLOW    TRUE)
    FetchContent_MakeAvailable(glfw)
endif()

find_package(glm QUIET)
if(NOT glm_FOUND)
    message(STATUS "GLM not found on the system; fetching it")
    FetchContent_Declare(glm
        GIT_REPOSITORY https://github.com/g-truc/glm.git
        GIT_TAG        1.0.1
        GIT_SHALLOW    TRUE)
    FetchContent_MakeAvailable(glm)
endif()
# Older system GLM packages export glm::glm only as "glm"
if(NOT TARGET glm::glm)
    add_library(glm::glm ALIAS glm)
endif()

# ufbx: single-file FBX loader (ufbx.c + ufbx.h), always downloaded
FetchContent_Declare(ufbx
    GIT_REPOSITORY https://github.com/ufbx/ufbx.git
    GIT_TAG        v0.23.1
    GIT_SHALLOW    TRUE)
FetchContent_MakeAvailable(ufbx)
add_library(ufbx STATIC ${ufbx_SOURCE_DIR}/ufbx.c)
target_include_directories(ufbx PUBLIC ${ufbx_SOURCE_DIR})

# stb_truetype: reads the menu's font (res/font.ttf), one header, always downloaded
set(STB_TRUETYPE_DIR "${CMAKE_BINARY_DIR}/stb")
file(DOWNLOAD
    https://raw.githubusercontent.com/nothings/stb/21866938dc8288aec83f31bb02e655a0d3847cd7/stb_truetype.h
    "${STB_TRUETYPE_DIR}/stb_truetype.h"
    EXPECTED_HASH SHA256=428cfe93520f2aed5e413a220b0db5bba5b17e2ebe5a64e4a8efa9eeeb67ec5f)

# libdrm (Linux only, optional): draws straight onto the screens through KMS
# when there's no desktop, e.g. HDMI and the MIPI panel on a headless Pi
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(PkgConfig QUIET)
    if(PKG_CONFIG_FOUND)
        pkg_check_modules(DRM QUIET IMPORTED_TARGET libdrm)
        # libcamera (optional): the Pi camera, e.g. on CSI-0
        pkg_check_modules(LIBCAMERA QUIET IMPORTED_TARGET libcamera)
    endif()
    if(NOT DRM_FOUND)
        message(STATUS "libdrm not found (apt install libdrm-dev): building without KMS, window only")
    endif()
    if(NOT LIBCAMERA_FOUND)
        message(STATUS "libcamera not found (apt install libcamera-dev): building without the camera")
    endif()
endif()

# quirc, with the camera: reads Wi-Fi QR codes held up to it
if(LIBCAMERA_FOUND)
    FetchContent_Declare(quirc
        GIT_REPOSITORY https://github.com/dlbeer/quirc.git
        GIT_TAG        v1.2
        GIT_SHALLOW    TRUE)
    FetchContent_GetProperties(quirc)
    if(NOT quirc_POPULATED)
        FetchContent_Populate(quirc)   # just its sources: its own Makefile builds tools we don't need
    endif()
    add_library(quirc STATIC
        ${quirc_SOURCE_DIR}/lib/decode.c
        ${quirc_SOURCE_DIR}/lib/identify.c
        ${quirc_SOURCE_DIR}/lib/quirc.c
        ${quirc_SOURCE_DIR}/lib/version_db.c)
    target_include_directories(quirc SYSTEM PUBLIC ${quirc_SOURCE_DIR}/lib)
endif()

# Face detection (optional, on by default with the camera): MediaPipe's
# BlazeFace model run with TensorFlow Lite, both downloaded. TensorFlow Lite is
# built from source the first time, which takes a while (20-40 min on a Pi 5).
if(LIBCAMERA_FOUND)
    set(CUBE_FACE_DETECTION_DEFAULT ON)
else()
    set(CUBE_FACE_DETECTION_DEFAULT OFF)
endif()
option(CUBE_FACE_DETECTION "Face detection with TensorFlow Lite" ${CUBE_FACE_DETECTION_DEFAULT})
if(CUBE_FACE_DETECTION)
    set(TFLITE_ENABLE_XNNPACK ON CACHE BOOL "" FORCE)   # fast CPU kernels (NEON on the Pi)
    set(TFLITE_ENABLE_GPU OFF CACHE BOOL "" FORCE)
    # Populated by hand so only what the app uses gets built (EXCLUDE_FROM_ALL),
    # not TensorFlow Lite's tools and examples
    FetchContent_Populate(tensorflow
        URL      https://github.com/tensorflow/tensorflow/archive/refs/tags/v2.22.0.tar.gz
        URL_HASH SHA256=9e46fa040ad7f960555679515b189ba2b342fd4c96517c952eee490b0eb52a91
        SOURCE_DIR ${FETCHCONTENT_BASE_DIR}/tensorflow-src
        BINARY_DIR ${FETCHCONTENT_BASE_DIR}/tensorflow-build
        SUBBUILD_DIR ${FETCHCONTENT_BASE_DIR}/tensorflow-subbuild)
    # Without this TensorFlow Lite downloads a second, unpinned copy of TensorFlow
    set(TENSORFLOW_SOURCE_DIR "${FETCHCONTENT_BASE_DIR}/tensorflow-src" CACHE PATH "" FORCE)
    add_subdirectory(${FETCHCONTENT_BASE_DIR}/tensorflow-src/tensorflow/lite
                     ${FETCHCONTENT_BASE_DIR}/tensorflow-build EXCLUDE_FROM_ALL)
    # Its headers as system headers, so they don't trip the app's warnings
    get_target_property(TFLITE_INCLUDES tensorflow-lite INTERFACE_INCLUDE_DIRECTORIES)
    set_target_properties(tensorflow-lite PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${TFLITE_INCLUDES}")

    # MediaPipe FaceDetector's model: BlazeFace short range (faces within ~2 m)
    set(FACE_MODEL "${CMAKE_BINARY_DIR}/models/blaze_face_short_range.tflite")
    file(DOWNLOAD
        https://storage.googleapis.com/mediapipe-models/face_detector/blaze_face_short_range/float16/1/blaze_face_short_range.tflite
        "${FACE_MODEL}"
        EXPECTED_HASH SHA256=b4578f35940bf5a1a655214a1cce5cab13eba73c1297cd78e1a04c2380b0152f)
endif()

# ---- App --------------------------------------------------------------------
file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS src/*.cpp)
if(NOT DRM_FOUND)
    list(FILTER SOURCES EXCLUDE REGEX "/display/kms-display\\.cpp$")
endif()
if(NOT LIBCAMERA_FOUND)
    list(FILTER SOURCES EXCLUDE REGEX "/camera/")
endif()
if(NOT CUBE_FACE_DETECTION)
    list(FILTER SOURCES EXCLUDE REGEX "/tracking/")
endif()
if(NOT LIBCAMERA_FOUND)
    list(FILTER SOURCES EXCLUDE REGEX "/tracking/eye-tracker\\.cpp$")
endif()
add_executable(cube ${SOURCES})

target_include_directories(cube PRIVATE src)
target_include_directories(cube SYSTEM PRIVATE "${STB_TRUETYPE_DIR}")
target_link_libraries(cube PRIVATE Vulkan::Vulkan glfw glm::glm ufbx)
if(DRM_FOUND)
    target_link_libraries(cube PRIVATE PkgConfig::DRM)
    target_compile_definitions(cube PRIVATE CUBE_KMS)
endif()
if(LIBCAMERA_FOUND)
    target_link_libraries(cube PRIVATE PkgConfig::LIBCAMERA quirc)
    target_compile_definitions(cube PRIVATE CUBE_CAMERA)
endif()
if(CUBE_FACE_DETECTION)
    target_link_libraries(cube PRIVATE tensorflow-lite)
    target_compile_definitions(cube PRIVATE CUBE_FACE_DETECTION)
    # next to the executable, in models/
    add_custom_command(TARGET cube POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:cube>/models"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${FACE_MODEL}" "$<TARGET_FILE_DIR:cube>/models/blaze_face_short_range.tflite"
        VERBATIM)
endif()
target_compile_definitions(cube PRIVATE
    # Radians everywhere, and Vulkan's 0..1 depth range instead of OpenGL's -1..1
    GLM_FORCE_RADIANS
    GLM_FORCE_DEPTH_ZERO_TO_ONE
    $<$<CONFIG:Debug>:DEBUG>
    $<$<PLATFORM_ID:Windows>:NOMINMAX WIN32_LEAN_AND_MEAN>)

if(MSVC)
    target_compile_options(cube PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(cube PRIVATE -Wall -Wextra)
endif()

# outputs/debug, outputs/release, ... for every generator (Visual Studio
# included, which would otherwise add its own Debug/Release subdirectory)
set_target_properties(cube PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_SOURCE_DIR}/outputs/$<LOWER_CASE:$<CONFIG>>")

# ---- Shaders ----------------------------------------------------------------
# GLSL under shaders/ is compiled to SPIR-V and copied to <exe dir>/shaders/
file(GLOB_RECURSE SHADER_SOURCES CONFIGURE_DEPENDS
    shaders/*.vert shaders/*.frag shaders/*.comp shaders/*.geom)

if(SHADER_SOURCES)
    if(Vulkan_GLSLC_EXECUTABLE)
        set(SHADER_COMPILER ${Vulkan_GLSLC_EXECUTABLE})
        set(SHADER_ARGS)
    elseif(Vulkan_GLSLANG_VALIDATOR_EXECUTABLE)
        set(SHADER_COMPILER ${Vulkan_GLSLANG_VALIDATOR_EXECUTABLE})
        set(SHADER_ARGS -V)
    else()
        message(FATAL_ERROR "No GLSL compiler found (glslc or glslangValidator); "
                            "install glslang-tools or the Vulkan SDK")
    endif()

    set(SPV_DIR "${CMAKE_BINARY_DIR}/shaders")
    set(SPV_FILES)
    foreach(src IN LISTS SHADER_SOURCES)
        file(RELATIVE_PATH rel "${PROJECT_SOURCE_DIR}/shaders" "${src}")
        set(spv "${SPV_DIR}/${rel}.spv")
        get_filename_component(spv_dir "${spv}" DIRECTORY)
        add_custom_command(
            OUTPUT  "${spv}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${spv_dir}"
            COMMAND ${SHADER_COMPILER} ${SHADER_ARGS} "${src}" -o "${spv}"
            DEPENDS "${src}"
            COMMENT "Compiling shader ${rel}"
            VERBATIM)
        list(APPEND SPV_FILES "${spv}")
    endforeach()

    add_custom_target(shaders DEPENDS ${SPV_FILES})
    add_dependencies(cube shaders)
    add_custom_command(TARGET cube POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${SPV_DIR}" "$<TARGET_FILE_DIR:cube>/shaders"
        VERBATIM)
endif()
