# Header-only and small libraries are fetched at pinned versions.
# OpenCV, ONNX Runtime, libcurl and libsodium come from the system or vcpkg (vcpkg.json).
include(FetchContent)
set(FETCHCONTENT_QUIET ON)

FetchContent_Declare(fmt URL https://github.com/fmtlib/fmt/archive/refs/tags/12.2.1.tar.gz
    URL_HASH SHA256=449374d74f31b67796dece454d59b93e6f1538efcce0e9ac78000c98142c139e DOWNLOAD_EXTRACT_TIMESTAMP OFF)
FetchContent_Declare(json URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
    URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa DOWNLOAD_EXTRACT_TIMESTAMP OFF)
FetchContent_Declare(tomlplusplus URL https://github.com/marzer/tomlplusplus/archive/refs/tags/v3.4.0.tar.gz
    URL_HASH SHA256=8517f65938a4faae9ccf8ebb36631a38c1cadfb5efa85d9a72e15b9e97d25155 DOWNLOAD_EXTRACT_TIMESTAMP OFF)
FetchContent_Declare(miniz URL https://github.com/richgel999/miniz/archive/refs/tags/3.1.2.tar.gz
    URL_HASH SHA256=98468f8924934b723276680f85238b6c78bf1f8b49b4459cc9b7214a20e2e9fb DOWNLOAD_EXTRACT_TIMESTAMP OFF)
FetchContent_Declare(cui URL https://github.com/yappologistic/CUI/archive/refs/tags/v1.5.0.tar.gz
    URL_HASH SHA256=3fe33f12c12562c5b32998afe4334608083eed789d93617b06fe7461c32ea662 DOWNLOAD_EXTRACT_TIMESTAMP OFF)

set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)  # miniz
set(BUILD_FUZZERS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(INSTALL_PROJECT OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(fmt json tomlplusplus miniz cui)
include(cmake/Cui.cmake)

add_library(etvr_doctest INTERFACE)
if(ETVR_BUILD_TESTS)
    FetchContent_Declare(doctest URL https://github.com/doctest/doctest/archive/refs/tags/v2.4.12.tar.gz
        URL_HASH SHA256=73381c7aa4dee704bd935609668cf41880ea7f19fa0504a200e13b74999c2d70 DOWNLOAD_EXTRACT_TIMESTAMP OFF SOURCE_SUBDIR none)
    FetchContent_MakeAvailable(doctest)
    target_include_directories(etvr_doctest INTERFACE "${doctest_SOURCE_DIR}/doctest")
endif()

find_package(Threads REQUIRED)
find_package(CURL REQUIRED)
find_package(OpenCV 4 REQUIRED COMPONENTS core imgproc imgcodecs videoio)
add_library(etvr_opencv INTERFACE)
target_include_directories(etvr_opencv SYSTEM INTERFACE ${OpenCV_INCLUDE_DIRS})
target_link_libraries(etvr_opencv INTERFACE opencv_core opencv_imgproc opencv_imgcodecs opencv_videoio Threads::Threads)

add_library(etvr_sodium INTERFACE)
find_package(unofficial-sodium CONFIG QUIET)
if(unofficial-sodium_FOUND)
    target_link_libraries(etvr_sodium INTERFACE unofficial-sodium::sodium)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SODIUM REQUIRED IMPORTED_TARGET libsodium)
    target_link_libraries(etvr_sodium INTERFACE PkgConfig::SODIUM)
endif()

# ETVR_ONNXRUNTIME_DIR: an unpacked ONNX Runtime release (include/ and lib/), else an installed package
set(ETVR_ONNXRUNTIME_DIR "" CACHE PATH "Unpacked ONNX Runtime release")
option(ETVR_FETCH_ONNXRUNTIME "Download the pinned ONNX Runtime" OFF)
if(ETVR_FETCH_ONNXRUNTIME)
    include(cmake/OnnxRuntime.cmake)
endif()
add_library(etvr_onnxruntime INTERFACE)
if(ETVR_ONNXRUNTIME_DIR)
    find_path(ORT_INCLUDE onnxruntime_cxx_api.h REQUIRED NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH
        PATHS "${ETVR_ONNXRUNTIME_DIR}/include" "${ETVR_ONNXRUNTIME_DIR}/build/native/include")
    find_library(ORT_LIB onnxruntime REQUIRED NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH
        PATHS "${ETVR_ONNXRUNTIME_DIR}/lib" "${ETVR_ONNXRUNTIME_DIR}/runtimes/win-x64/native")
    target_include_directories(etvr_onnxruntime SYSTEM INTERFACE "${ORT_INCLUDE}")
    target_link_libraries(etvr_onnxruntime INTERFACE "${ORT_LIB}")
else()
    find_package(onnxruntime CONFIG REQUIRED)
    target_link_libraries(etvr_onnxruntime INTERFACE onnxruntime::onnxruntime)
endif()

# Headers only: the library ships with the calibration overlay and is loaded at runtime (src/vr/openvr_loader)
add_library(etvr_openvr INTERFACE)
target_include_directories(etvr_openvr SYSTEM INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/openvr")
