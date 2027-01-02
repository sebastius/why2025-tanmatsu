// Text editor rules for Setup and the custom-colour field. Portable (no ESP-IDF): tested on a PC by
// cpc-badge-app/test/test_edit.c.
//
// Every field's limit comes from the size of the setting it is saved into (minus the terminating NUL), so the
// editor can never hold more than the destination can take, and saving never shortens what was typed.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "app.h"

#define EDIT_PASS_MIN 6  // shortest venue passphrase accepted

typedef enum {
    EDIT_OK = 0,
    EDIT_FULL,         // character refused: the field is at its maximum length
    EDIT_BAD_CHAR,     // character refused: not printable ASCII
    EDIT_EMPTY,        // cannot save: the field may not be empty
    EDIT_TOO_SHORT,    // cannot save: passphrase shorter than EDIT_PASS_MIN
    EDIT_BAD_COLOUR,   // cannot save: not #RRGGBB
    EDIT_TOO_LONG,     // cannot save: longer than the destination (only possible if the buffer was filled elsewhere)
} edit_status_t;

// Maximum number of characters for a field (destination size - 1). 0 for EDIT_NONE.
size_t edit_max_len(edit_field_t f);

// Copies src into dst only if it fits completely, NUL included. Never truncates: returns false and leaves dst
// unchanged when it does not fit.
bool edit_copy(char* dst, size_t dst_size, const char* src);

// Opens the editor on a field with its current value in buf (buf_size >= edit_max_len(f) + 1).
void edit_begin(edit_field_t f, const settings_t* s, char* buf, size_t buf_size);

// Appends one typed character, or refuses it (EDIT_FULL, EDIT_BAD_CHAR) and leaves buf unchanged.
edit_status_t edit_insert(edit_field_t f, char* buf, size_t buf_size, char ch);

// Removes the last character.
void edit_backspace(char* buf);

// Saves buf into the setting it belongs to. On anything but EDIT_OK the setting is unchanged and the editor
// should stay open. EDIT_HEX writes *colour instead of a setting.
edit_status_t edit_commit(edit_field_t f, const char* buf, settings_t* s, cpc_rgb_t* colour);

// Short English text for a status, for the status line.
const char* edit_status_text(edit_status_t st, edit_field_t f, char* out, size_t out_size);
