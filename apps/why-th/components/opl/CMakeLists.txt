# Music: an OPL3 (ymfm, submodule ymfm/, BSD-3-Clause) playing MIDI with a Miles (AIL) timbre bank.
# SPDX-FileCopyrightText: 2026 Anne Jan Brouwer
# SPDX-License-Identifier: MIT
idf_component_register(
    SRCS opl_chip.cpp opl_midi.c midi_file.c
         ymfm/src/ymfm_opl.cpp ymfm/src/ymfm_adpcm.cpp ymfm/src/ymfm_pcm.cpp
    INCLUDE_DIRS include
    PRIV_INCLUDE_DIRS ymfm/src
    LDFRAGMENTS linker.lf)
# ymfm (upstream, unchanged): its debug printf formats assume a 32 bit uint32_t of type int.
set_source_files_properties(ymfm/src/ymfm_opl.cpp ymfm/src/ymfm_adpcm.cpp ymfm/src/ymfm_pcm.cpp PROPERTIES COMPILE_OPTIONS "-Wno-format;-Wno-unused-variable;-Wno-unused-but-set-variable")
target_compile_options(${COMPONENT_LIB} PRIVATE -O2)
