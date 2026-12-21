# ESP-IDF component (the badge app). Desktop tests use the Makefile instead.
idf_component_register(SRCS src/cpc_crypto.c src/cpc_canvas.c src/cpc_discovery.c INCLUDE_DIRS include)
# Stack guard (CPP 0.2.1): a core function with a stack frame above 2048 bytes is a build error. The core runs on
# the 16 KB main task and in the NimBLE host task (4 KB). See docs/DEVELOPMENT_HISTORY.md (0.2.1).
target_compile_options(${COMPONENT_LIB} PRIVATE -Werror=frame-larger-than=2048)
