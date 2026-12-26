target_link_libraries(etvr_trackers PRIVATE ${CMAKE_DL_LIBS})  # onnx_runtime.cpp loads CUDA's libraries
# The search in ahsf.cpp and the blur in ransac.cpp are written for vector instructions, which -O2 of some compilers does not use:
# without them the blur is slower than OpenCV's. GCC 11 makes slow code of fast_operators.cpp at -O2: the models take a third longer
if(NOT MSVC)
    set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/trackers/ahsf.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/src/trackers/ransac.cpp"
                                "${CMAKE_CURRENT_SOURCE_DIR}/src/trackers/fast_operators.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/src/trackers/winograd.cpp"
                                PROPERTIES COMPILE_OPTIONS "$<$<NOT:$<CONFIG:Debug>>:-O3>")
endif()
if(APPLE)
    target_link_libraries(etvr_trackers PRIVATE "-framework CoreML")
    set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/trackers/core_ml_session_mac.mm" PROPERTIES COMPILE_OPTIONS -fobjc-arc)
endif()
