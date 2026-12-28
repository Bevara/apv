cmake_minimum_required(VERSION 3.7)
project(Filters)

include(filters.cmake)

add_definitions(-fpic)

SET(APV_SRC
        ${CMAKE_CURRENT_SOURCE_DIR}/dec_apv.c
)

SET(APV_LIBS
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/liboapv.a
)

SET(APV_INC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/dec_apv.c
        PROPERTIES COMPILE_FLAGS "-O3 -msimd128")

add_filter(apv
        "${APV_SRC}"
        "${APV_LIBS}"
        []
        ""
        "${APV_INC}"
        ""
        "1")
