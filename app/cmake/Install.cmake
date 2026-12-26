# cmake --install <build> --component EyeTrackVR --prefix <folder>: the app as it ships. The folders are where core/paths.cpp,
# platform/bundle_paths.cpp and the registrations in src/vr look for them. The component leaves out what the dependencies install.
set(ETVR_REPO "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(ETVR_RESOURCES "${ETVR_REPO}/eyetrackapp")
# The version is read while configuring
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ETVR_REPO}/version.txt")

# Models live in Git LFS: a clone without it has small text files in their place
file(GLOB ETVR_MODELS CONFIGURE_DEPENDS "${ETVR_RESOURCES}/assets/models/NEXT_*.onnx")
list(APPEND ETVR_MODELS "${ETVR_RESOURCES}/assets/models/pfld-sim.onnx")
install(CODE "
    set(models \"${ETVR_MODELS}\")
    foreach(model IN LISTS models)
        file(READ \"\${model}\" start LIMIT 8)
        if(start STREQUAL \"version \")
            message(FATAL_ERROR \"\${model} is a Git LFS pointer; run: git lfs pull\")
        endif()
    endforeach()" COMPONENT EyeTrackVR)

install(TARGETS EyeTrackVR RUNTIME DESTINATION . COMPONENT EyeTrackVR)
install(FILES ${ETVR_MODELS} DESTINATION assets/models COMPONENT EyeTrackVR)
install(DIRECTORY "${ETVR_RESOURCES}/assets/audio" "${ETVR_RESOURCES}/assets/images" DESTINATION assets COMPONENT EyeTrackVR
    FILES_MATCHING PATTERN "*.wav" PATTERN "*.png" PATTERN "*.ico")
install(DIRECTORY "${ETVR_RESOURCES}/lang" DESTINATION . COMPONENT EyeTrackVR FILES_MATCHING PATTERN "*.toml")
install(FILES "${ETVR_RESOURCES}/contributions/notice.json" DESTINATION contributions COMPONENT EyeTrackVR)

# License notices of what is linked in or shipped beside the app
install(FILES "${ETVR_REPO}/LICENSE" DESTINATION . COMPONENT EyeTrackVR)
foreach(name fmt json tomlplusplus miniz cui onnxruntime directml)
    # The deeper ones: CUI's fonts, icons and Unicode data
    file(GLOB notices "${${name}_SOURCE_DIR}/LICENSE*" "${${name}_SOURCE_DIR}/THIRD_PARTY.md" "${${name}_SOURCE_DIR}/ThirdPartyNotices.txt"
        "${${name}_SOURCE_DIR}/assets/fonts/LICENSE*" "${${name}_SOURCE_DIR}/third_party/LICENSE*")
    if(${name}_SOURCE_DIR AND notices)
        install(FILES ${notices} DESTINATION licenses/${name} COMPONENT EyeTrackVR)
    endif()
endforeach()

if(WIN32 AND ETVR_FETCH_ONNXRUNTIME)
    file(GLOB notices "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share/*/copyright")
    foreach(notice IN LISTS notices)
        cmake_path(GET notice PARENT_PATH port)
        cmake_path(GET port FILENAME port)
        install(FILES "${notice}" DESTINATION licenses/${port} COMPONENT EyeTrackVR)
    endforeach()

    # FFmpeg as OpenCV's Python package ships it: opens network cameras and writes the recordings. OpenCV loads it by this name
    set(ffmpeg "${CMAKE_CURRENT_BINARY_DIR}/ffmpeg")
    string(REPLACE "." "" opencv_digits "${OpenCV_VERSION}")
    set(ffmpeg_dll "${ffmpeg}/opencv_videoio_ffmpeg${opencv_digits}_64.dll")
    file(DOWNLOAD https://raw.githubusercontent.com/opencv/opencv_3rdparty/bd9418020a5c342be979c56d6e6434261959d3af/ffmpeg/opencv_videoio_ffmpeg_64.dll
        "${ffmpeg_dll}" TLS_VERIFY ON EXPECTED_HASH SHA256=131d7657a173f659de69e1e331916e4a9c0d8cf7bde7201a6988af6056b94853)
    file(DOWNLOAD https://raw.githubusercontent.com/opencv/opencv/4.14.0/3rdparty/ffmpeg/license.txt
        "${ffmpeg}/license.txt" TLS_VERIFY ON EXPECTED_HASH SHA256=1f9d4168b4a9a2bdd1851023735a41d0ab09ffa5fcc1a721a99ebc1d7d35a9c5)
    install(FILES "${ffmpeg}/license.txt" DESTINATION licenses/ffmpeg COMPONENT EyeTrackVR)
    list(APPEND ETVR_RUNTIME_DLLS "${ffmpeg_dll}")

    # Beside the exe, or Windows takes its own older ONNX Runtime and DirectML. The tests are in the same folder
    install(FILES ${ETVR_RUNTIME_DLLS} DESTINATION . COMPONENT EyeTrackVR)
    add_custom_target(etvr_runtime_dlls ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:EyeTrackVR>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ETVR_RUNTIME_DLLS} "$<TARGET_FILE_DIR:EyeTrackVR>")

    # The C++ runtime, so no redistributable is needed
    set(CMAKE_INSTALL_SYSTEM_RUNTIME_DESTINATION .)
    set(CMAKE_INSTALL_SYSTEM_RUNTIME_COMPONENT EyeTrackVR)
    include(InstallRequiredSystemLibraries)

    # packaging/windows/build.bat puts these there; a source tree runs them from the same places
    install(DIRECTORY "${ETVR_REPO}/overlay/windows/" DESTINATION tools COMPONENT EyeTrackVR
        FILES_MATCHING PATTERN "*.exe" PATTERN "*.dll" PATTERN "assets/*" PATTERN "licenses/*")
    install(DIRECTORY "${ETVR_REPO}/build/steamvr_driver/eyetrackvr" DESTINATION steamvr_driver COMPONENT EyeTrackVR)
    install(DIRECTORY "${ETVR_REPO}/build/openxr_layer/eyetrackvr_openxr_layer/" DESTINATION openxr_layer COMPONENT EyeTrackVR)
endif()

if(APPLE)
    # packaging/macos/build.sh makes the .app from the installed folder
    add_executable(etvr_macos_icon EXCLUDE_FROM_ALL packaging/macos/icon.cpp)
    target_link_libraries(etvr_macos_icon PRIVATE etvr_ui)
endif()
if(APPLE AND ETVR_FETCH_ONNXRUNTIME)
    set_target_properties(EyeTrackVR PROPERTIES INSTALL_RPATH "@executable_path;@executable_path/../Frameworks")
    install(DIRECTORY "${ETVR_ONNXRUNTIME_DIR}/lib/" DESTINATION . COMPONENT EyeTrackVR
        FILES_MATCHING PATTERN "libonnxruntime.1*.dylib" PATTERN "*.dSYM" EXCLUDE PATTERN "cmake" EXCLUDE PATTERN "pkgconfig" EXCLUDE)
endif()
