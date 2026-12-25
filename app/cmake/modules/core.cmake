configure_file("${CMAKE_CURRENT_SOURCE_DIR}/src/core/version.hpp.in" "${CMAKE_CURRENT_BINARY_DIR}/generated/core/version.hpp" @ONLY)
target_include_directories(etvr_core PUBLIC "${CMAKE_CURRENT_BINARY_DIR}/generated")
# Lets a developer build run from the build folder. Releases must not contain the path of the machine that built them
target_compile_definitions(etvr_core PRIVATE
    ETVR_DEV_RESOURCES="$<$<NOT:$<BOOL:${ETVR_RELEASE_BUILD}>>:${CMAKE_CURRENT_SOURCE_DIR}/../eyetrackapp>")
if(WIN32)
    target_link_libraries(etvr_core PUBLIC shell32 ole32)
endif()
