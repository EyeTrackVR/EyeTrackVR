# ETVR_FETCH_ONNXRUNTIME: downloads the pinned ONNX Runtime and sets ETVR_ONNXRUNTIME_DIR.
# Windows: 1.24.4 is the newest DirectML package, and what the Python app ships there. DirectML.dll is a package of its own.
if(WIN32)
    # NuGet packages are zip files
    FetchContent_Declare(onnxruntime DOWNLOAD_NAME onnxruntime.zip DOWNLOAD_EXTRACT_TIMESTAMP OFF
        URL https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime.directml/1.24.4/microsoft.ml.onnxruntime.directml.1.24.4.nupkg
        URL_HASH SHA256=57e9f11b73437bef7a309496135d4c1f96b1a8e9ddba60013fa27bfc1d788681)
    FetchContent_Declare(directml DOWNLOAD_NAME directml.zip DOWNLOAD_EXTRACT_TIMESTAMP OFF
        URL https://api.nuget.org/v3-flatcontainer/microsoft.ai.directml/1.15.4/microsoft.ai.directml.1.15.4.nupkg
        URL_HASH SHA256=4e7cb7ddce8cf837a7a75dc029209b520ca0101470fcdf275c1f49736a3615b9)
    FetchContent_MakeAvailable(onnxruntime directml)
    set(ETVR_RUNTIME_DLLS "${onnxruntime_SOURCE_DIR}/runtimes/win-x64/native/onnxruntime.dll" "${directml_SOURCE_DIR}/bin/x64-win/DirectML.dll")
else()
    if(APPLE)
        set(platform osx-arm64)
        set(sha256 8ddca23f532b9d4fbb279ba9b08dab6c0ac94fdc9aec2eb44a1db7049216c043)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
        set(platform linux-aarch64)
        set(sha256 81a46251dd90da4122f4b9ceb4433f836fbc79ee1eddffca7c09033af81a1939)
    else()
        set(platform linux-x64)
        set(sha256 bb169b7e374731730d2ae406fb39de7be4b315f413a9132efe896261c31bb503)
        set(webgpu_wheel 98/57/656e7b4071d754674fc9f749bcd9dc0229efc685b084ca71932a34d7cad4/onnxruntime_ep_webgpu-0.6.0-py3-none-manylinux_2_28_x86_64.whl)
        set(webgpu_sha256 791d991f2779ae23cdd273d4689413e798080cfa4b736012ec53da8cd14a7c79)
    endif()
    FetchContent_Declare(onnxruntime DOWNLOAD_EXTRACT_TIMESTAMP OFF
        URL https://github.com/microsoft/onnxruntime/releases/download/v1.32.0/onnxruntime-${platform}-1.32.0.tgz
        URL_HASH SHA256=${sha256})
    FetchContent_MakeAvailable(onnxruntime)
    if(webgpu_wheel)
        # The plugin that reaches any GPU through Vulkan; Windows has DirectML and macOS Core ML. Not for arm64: ONNX Runtime
        # does not see a GPU that is no PCI card, as in a Steam Frame. Wheels are zip files. A new version has to take the ONNX
        # Runtime above: https://pypi.org/project/onnxruntime-ep-webgpu
        FetchContent_Declare(webgpu DOWNLOAD_NAME webgpu.zip DOWNLOAD_EXTRACT_TIMESTAMP OFF
            URL https://files.pythonhosted.org/packages/${webgpu_wheel} URL_HASH SHA256=${webgpu_sha256})
        FetchContent_MakeAvailable(webgpu)
        # Beside ONNX Runtime, see trackers/tracking_device.cpp
        install(FILES "${webgpu_SOURCE_DIR}/onnxruntime_ep_webgpu/libonnxruntime_providers_webgpu.so" DESTINATION lib COMPONENT EyeTrackVR)
        file(GLOB notices "${webgpu_SOURCE_DIR}/*.dist-info/licenses/*")
        install(FILES ${notices} DESTINATION licenses/onnxruntime-webgpu COMPONENT EyeTrackVR)
    endif()
endif()
set(ETVR_ONNXRUNTIME_DIR "${onnxruntime_SOURCE_DIR}")
