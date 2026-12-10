# libxmp-lite: libxmp's player with the MOD, S3M, XM and IT loaders only, as upstream's lite/ build makes it
# (lite/src/Makefile and lite/src/loaders/Makefile). libxmp is MIT licensed (libxmp/README).
set(X ${CMAKE_CURRENT_LIST_DIR}/libxmp)
if(NOT EXISTS ${X}/src/player.c)
    message(FATAL_ERROR "libxmp is missing. Run: git submodule update --init apps/why-modplayer/components/libxmp/libxmp")
endif()
set(xmp_srcs virtual.c format.c period.c player.c read_event.c misc.c dataio.c lfo.c scan.c control.c filter.c
    effects.c flow.c mixer.c mix_all.c load_helpers.c load.c filetype.c hio.c smix.c memio.c rng.c win32.c
    loaders/common.c loaders/itsex.c loaders/sample.c loaders/xm_load.c loaders/mod_load.c loaders/s3m_load.c
    loaders/it_load.c)
list(TRANSFORM xmp_srcs PREPEND ${X}/src/)
idf_component_register(SRCS ${xmp_srcs} INCLUDE_DIRS libxmp/include)
target_compile_definitions(${COMPONENT_LIB} PUBLIC LIBXMP_STATIC)
target_compile_definitions(${COMPONENT_LIB} PRIVATE LIBXMP_CORE_PLAYER HAVE_POWF)
target_compile_options(${COMPONENT_LIB} PRIVATE -w -O2)
