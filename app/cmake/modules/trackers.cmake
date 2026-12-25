target_link_libraries(etvr_trackers PRIVATE ${CMAKE_DL_LIBS})  # onnx_runtime.cpp loads CUDA's libraries
# The search in ahsf.cpp is written for vector instructions, which -O2 of some compilers does not use
if(NOT MSVC)
    set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/trackers/ahsf.cpp" PROPERTIES COMPILE_OPTIONS "$<$<NOT:$<CONFIG:Debug>>:-O3>")
endif()
