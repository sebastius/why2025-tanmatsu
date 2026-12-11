# FFmpeg 7.1.1 (LGPL 2.1), only the H.264 decoder and parser and the MP4 (mov) demuxer, C without assembly.
idf_component_register(INCLUDE_DIRS "include")
foreach(lib avformat avcodec avutil)
    add_prebuilt_library(ff_${lib} "${CMAKE_CURRENT_SOURCE_DIR}/lib/lib${lib}.a")
endforeach()
target_link_libraries(${COMPONENT_LIB} INTERFACE ff_avformat ff_avcodec ff_avutil m idf::pthread)
