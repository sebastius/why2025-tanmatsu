# libwebp 1.5.0 (webmproject/libwebp, BSD-3-Clause, see COPYING and PATENTS): only the decoder, plain C (the SIMD
# files of other CPUs are left out), for the thumbnails Immich sends as WebP.
file(GLOB SRCS src/dec/*.c src/dsp/*.c src/utils/*.c)
idf_component_register(SRCS ${SRCS} INCLUDE_DIRS "src" ".")
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -w)
