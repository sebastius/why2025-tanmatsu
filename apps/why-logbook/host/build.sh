#!/usr/bin/env bash
# The app for a PC, for tests: host/build/logbook-why2025 and -tanmatsu
set -e
cd "$(dirname "$0")"
mkdir -p build
cd ../fonts && ld -r -b binary -z noexecstack -o ../host/build/fonts.o *.ttf
cd ../main && ld -r -b binary -z noexecstack -o ../host/build/web.o web.html
# ESP-IDF names the symbols after the file with _ for each odd character, as ld does
for d in why2025 tanmatsu; do
  flags=""; [ $d = tanmatsu ] && flags=-DHOST_TANMATSU
  gcc -std=gnu17 -g -O1 -fsanitize=address,undefined -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-format-truncation \
    -Wno-misleading-indentation -DHOST $flags -DWEB_PORT=8099 -D_GNU_SOURCE -I. $(ls *.c | grep -v -e plat_badge -e net.c -e selfreg) ../host/plat_host.c ../host/build/*.o \
    -lm -lz -lpthread -o ../host/build/logbook-$d
done
