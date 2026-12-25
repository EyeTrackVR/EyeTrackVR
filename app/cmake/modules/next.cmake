# The refinement's fit and per-frame loops rely on auto-vectorization, which older GCCs only do at -O3
if(NOT MSVC)
    set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/next/next_refinement.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/next/next_refinement_fit.cpp" PROPERTIES COMPILE_OPTIONS "$<$<NOT:$<CONFIG:Debug>>:-O3>")
endif()
