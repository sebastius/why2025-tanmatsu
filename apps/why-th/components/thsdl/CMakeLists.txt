# SDL 2 / SDL_mixer stand-in for CorsixTH (the platform layer is in main/). SPDX-License-Identifier: MIT
idf_component_register(SRCS thsdl.c thsdl_mixer.c INCLUDE_DIRS include PRIV_REQUIRES opl)
