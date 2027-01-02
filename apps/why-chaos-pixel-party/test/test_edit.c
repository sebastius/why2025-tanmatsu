// Desktop tests for the badge's text editor rules (main/edit.c): maximum and too-long input per field.
// Built with -O2 -Wall -Wextra -Werror -Wformat-truncation=2: no warning is suppressed.
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "edit.h"

static int fails, checks;
#define CHECK(c)                                                    \
    do {                                                            \
        checks++;                                                   \
        if (!(c)) {                                                 \
            fails++;                                                \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);     \
        }                                                           \
    } while (0)

static void defaults(settings_t* s) {
    memset(s, 0, sizeof(*s));
    strcpy(s->venue_id, "home");
    strcpy(s->passphrase, "cpc-home-test");
    strcpy(s->zone, "D2");
}

// Types n characters (cycling a..z) into an empty editor; returns how many were accepted.
static int type_n(edit_field_t f, char* buf, size_t cap, int n, edit_status_t* last) {
    int ok = 0;
    buf[0] = 0;
    for (int i = 0; i < n; i++) {
        *last = edit_insert(f, buf, cap, (char)('a' + i % 26));
        if (*last == EDIT_OK) ok++;
    }
    return ok;
}

static void test_limits(void) {
    settings_t s;
    CHECK(edit_max_len(EDIT_NICK) == 15 && edit_max_len(EDIT_NICK) == sizeof(s.nickname) - 1);
    CHECK(edit_max_len(EDIT_VENUE) == 23 && edit_max_len(EDIT_VENUE) == sizeof(s.venue_id) - 1);
    CHECK(edit_max_len(EDIT_PASS) == 47 && edit_max_len(EDIT_PASS) == sizeof(s.passphrase) - 1);
    CHECK(edit_max_len(EDIT_ZONE) == CPC_ZONE_LEN && edit_max_len(EDIT_ZONE) == sizeof(s.zone) - 1);
    CHECK(edit_max_len(EDIT_HEX) == 7);
    CHECK(edit_max_len(EDIT_NONE) == 0);
    app_t a;  // the editor buffer is big enough for every field
    for (int f = EDIT_VENUE; f <= EDIT_HEX; f++) CHECK(edit_max_len((edit_field_t)f) < sizeof(a.edit_buf));
}

// Per field: exactly max characters are accepted, the next one is refused with EDIT_FULL (not dropped
// silently), the buffer is unchanged by the refusal, and saving keeps every character.
static void test_max_and_too_long(edit_field_t f, size_t member_off, size_t member_size) {
    char          buf[64];
    edit_status_t last = EDIT_OK;
    size_t        max  = edit_max_len(f);
    int           ok   = type_n(f, buf, sizeof(buf), (int)max + 5, &last);
    CHECK((size_t)ok == max);
    CHECK(last == EDIT_FULL);
    CHECK(strlen(buf) == max);
    char before[64];
    strcpy(before, buf);
    CHECK(edit_insert(f, buf, sizeof(buf), 'z') == EDIT_FULL && strcmp(buf, before) == 0);
    settings_t s;
    defaults(&s);
    CHECK(edit_commit(f, buf, &s, NULL) == EDIT_OK);
    const char* saved = (const char*)&s + member_off;
    // nothing cut off (the zone is stored upper case by design)
    CHECK(strlen(saved) == max && (f == EDIT_ZONE ? strncasecmp(saved, buf, max) : memcmp(saved, buf, max)) == 0);
    CHECK(saved[max] == 0 && max + 1 == member_size);              // NUL inside the field

    // a buffer longer than the field (only possible if filled elsewhere) is refused, setting unchanged
    char too_long[64];
    memset(too_long, 'x', max + 1);
    too_long[max + 1] = 0;
    settings_t t;
    defaults(&t);
    settings_t t0 = t;
    CHECK(edit_commit(f, too_long, &t, NULL) == EDIT_TOO_LONG);
    CHECK(memcmp(&t, &t0, sizeof(t)) == 0);
    // backspace makes room again
    edit_backspace(buf);
    CHECK(edit_insert(f, buf, sizeof(buf), 'q') == EDIT_OK && strlen(buf) == max);
}

static void test_rules(void) {
    settings_t s;
    char       buf[64];
    cpc_rgb_t  c = 0;
    char       msg[48];

    // passphrase: minimum 6 kept; 5 refused and the old one stays
    defaults(&s);
    CHECK(edit_commit(EDIT_PASS, "12345", &s, NULL) == EDIT_TOO_SHORT && strcmp(s.passphrase, "cpc-home-test") == 0);
    CHECK(edit_commit(EDIT_PASS, "123456", &s, NULL) == EDIT_OK && strcmp(s.passphrase, "123456") == 0);
    CHECK(strstr(edit_status_text(EDIT_TOO_SHORT, EDIT_PASS, msg, sizeof(msg)), "6") != NULL);
    CHECK(strstr(edit_status_text(EDIT_FULL, EDIT_NICK, msg, sizeof(msg)), "15") != NULL);
    // venue ID and zone may not be empty; nickname may (anonymous)
    defaults(&s);
    CHECK(edit_commit(EDIT_VENUE, "", &s, NULL) == EDIT_EMPTY && strcmp(s.venue_id, "home") == 0);
    CHECK(edit_commit(EDIT_ZONE, "", &s, NULL) == EDIT_EMPTY && strcmp(s.zone, "D2") == 0);
    strcpy(s.nickname, "zebra");
    CHECK(edit_commit(EDIT_NICK, "", &s, NULL) == EDIT_OK && s.nickname[0] == 0);
    // zone is stored upper case
    CHECK(edit_commit(EDIT_ZONE, "b12", &s, NULL) == EDIT_OK && strcmp(s.zone, "B12") == 0);
    // colours
    CHECK(edit_commit(EDIT_HEX, "#12aBef", &s, &c) == EDIT_OK && c == 0x12ABEF);
    CHECK(edit_commit(EDIT_HEX, "#12345", &s, &c) == EDIT_BAD_COLOUR);
    // control characters are refused, printable ones accepted
    buf[0] = 0;
    CHECK(edit_insert(EDIT_NICK, buf, sizeof(buf), '\n') == EDIT_BAD_CHAR && buf[0] == 0);
    CHECK(edit_insert(EDIT_NICK, buf, sizeof(buf), (char)0x7f) == EDIT_BAD_CHAR);
    CHECK(edit_insert(EDIT_NICK, buf, sizeof(buf), '~') == EDIT_OK && strcmp(buf, "~") == 0);
    // a small buffer is never overrun, whatever the field allows
    char small[4] = "";
    edit_status_t last;
    CHECK(type_n(EDIT_PASS, small, sizeof(small), 10, &last) == 3 && last == EDIT_FULL && strlen(small) == 3);
    // edit_copy never truncates
    char d[5] = "keep";
    CHECK(!edit_copy(d, sizeof(d), "toolong") && strcmp(d, "keep") == 0);
    CHECK(edit_copy(d, sizeof(d), "abcd") && strcmp(d, "abcd") == 0);
    // opening the editor loads the current value
    defaults(&s);
    edit_begin(EDIT_VENUE, &s, buf, sizeof(buf));
    CHECK(strcmp(buf, "home") == 0);
    edit_begin(EDIT_HEX, &s, buf, sizeof(buf));
    CHECK(strcmp(buf, "#") == 0);
}

int main(void) {
    test_limits();
    test_max_and_too_long(EDIT_NICK, offsetof(settings_t, nickname), sizeof(((settings_t*)0)->nickname));
    test_max_and_too_long(EDIT_VENUE, offsetof(settings_t, venue_id), sizeof(((settings_t*)0)->venue_id));
    test_max_and_too_long(EDIT_PASS, offsetof(settings_t, passphrase), sizeof(((settings_t*)0)->passphrase));
    test_max_and_too_long(EDIT_ZONE, offsetof(settings_t, zone), sizeof(((settings_t*)0)->zone));
    test_rules();
    printf("%d editor checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
