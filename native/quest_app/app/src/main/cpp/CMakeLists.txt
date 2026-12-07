# The calibration scene: EyeTrackVR-Calibration-Overlay's own sources (modes,
# presenter, geometry, text, OpenXR + Vulkan backend), unchanged, plus the
# Android entry point in overlay_android.cpp. Same dots, timing and UDP
# protocol as on the PC.
cmake_minimum_required(VERSION 3.22.1)
project(etvr_overlay LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)

# The overlay release packaging/fetch_overlay.py pins. -PetvrOverlaySrc=<checkout>
# (or ETVR_OVERLAY_SRC) builds a local checkout instead.
set(ETVR_OVERLAY_SRC "" CACHE PATH "EyeTrackVR-Calibration-Overlay checkout to build instead of the pinned release")
if(ETVR_OVERLAY_SRC)
    set(overlay_SOURCE_DIR "${ETVR_OVERLAY_SRC}")
else()
    FetchContent_Declare(overlay
        GIT_REPOSITORY https://github.com/EyeTrackVR/EyeTrackVR-Calibration-Overlay.git
        GIT_TAG 2bda18d05975b92bf96c88b353872a5cdeef5fa2  # v0.5.1
        GIT_SUBMODULES ""
        SOURCE_SUBDIR none)  # its own CMakeLists is for the desktop build
    FetchContent_MakeAvailable(overlay)
endif()
if(NOT EXISTS "${overlay_SOURCE_DIR}/src/xr_app.cpp")
    message(FATAL_ERROR "No overlay sources in ${overlay_SOURCE_DIR}")
endif()

FetchContent_Declare(stb
    GIT_REPOSITORY https://github.com/nothings/stb.git
    GIT_TAG f58f558c120e9b32c217290b80bad1a0729fbb2c
    SOURCE_SUBDIR none)
FetchContent_MakeAvailable(stb)

find_package(OpenXR REQUIRED CONFIG)  # org.khronos.openxr:openxr_loader_for_android (prefab)

file(GLOB OVERLAY_SOURCES "${overlay_SOURCE_DIR}/src/*.cpp")
# The desktop entry point, the SteamVR backend and the headless simulator.
list(FILTER OVERLAY_SOURCES EXCLUDE REGEX "/(main|ovr_app|sim_app|sim_hmd|stb_image_write)\\.cpp$")

# The bundled font goes into the library; overlay_android.cpp writes it out for
# the text renderer, which loads fonts by path.
set(FONT "${overlay_SOURCE_DIR}/external/font/OpenSans-Regular.ttf")
file(READ "${FONT}" FONT_HEX HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," FONT_BYTES "${FONT_HEX}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/font_data.cpp"
    "extern const unsigned char etvr_font[] = {${FONT_BYTES}};\nextern const unsigned long etvr_font_size = sizeof(etvr_font);\n")

set(GLUE "${ANDROID_NDK}/sources/android/native_app_glue")
add_library(native_app_glue STATIC "${GLUE}/android_native_app_glue.c")
target_include_directories(native_app_glue PUBLIC "${GLUE}")

add_library(etvr_overlay SHARED
    overlay_android.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/font_data.cpp"
    ${OVERLAY_SOURCES})
target_include_directories(etvr_overlay PRIVATE "${overlay_SOURCE_DIR}/src" "${stb_SOURCE_DIR}")
# Android needs its own struct chained into xrCreateInstance. xr_app.cpp is built
# as released, so its one call is routed through etvr_create_instance instead.
set_source_files_properties("${overlay_SOURCE_DIR}/src/xr_app.cpp"
    PROPERTIES COMPILE_DEFINITIONS "xrCreateInstance=etvr_create_instance")
target_link_libraries(etvr_overlay PRIVATE native_app_glue OpenXR::openxr_loader vulkan android log)
target_link_options(etvr_overlay PRIVATE -u ANativeActivity_onCreate)
