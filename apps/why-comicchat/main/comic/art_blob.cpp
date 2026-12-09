#include "art_blob.h"
#include <stdio.h>
#include <sys/stat.h>
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_rom_crc.h"

// Looked for in this order. The last two are where a downloaded copy goes.
static const char *const PATHS[] = {
    "/sd/apps/com.github.sebastius.comicchat/art.bin",
    "/int/apps/com.github.sebastius.comicchat/art.bin",
    "/sd/comicchat/art.bin",
    "/int/comicchat/art.bin",
};

bool artBlobLoad(char *err, int errLen, bool *missing) {
  *missing = false;
  for (const char *p : PATHS) {
    FILE *f = fopen(p, "rb");
    if (!f) continue;
    size_t n = fread(ART_BLOB, 1, ART_BLOB_SIZE, f);
    int extra = fgetc(f);
    fclose(f);
    if (n != ART_BLOB_SIZE || extra != EOF) {
      snprintf(err, errLen, "%s has the wrong size (%u bytes, expected %u).", p, (unsigned)n, (unsigned)ART_BLOB_SIZE);
      continue;  // another copy may be fine
    }
    uint32_t crc = esp_rom_crc32_le(0, ART_BLOB, ART_BLOB_SIZE);
    if (crc != ART_BLOB_CRC) {
      snprintf(err, errLen, "%s is damaged or from another version of the app.", p);
      continue;
    }
    printf("art: loaded %s (%u bytes)\n", p, (unsigned)ART_BLOB_SIZE);
    return true;
  }
  if (!err[0]) {
    snprintf(err, errLen, "The comic drawings (art.bin) are not on this device.");
    *missing = true;
  }
  return false;
}

bool artBlobDownload(void (*progress)(int), char *err, int errLen) {
  char url[160];
  snprintf(url, sizeof(url), ART_URL, (unsigned)ART_BLOB_CRC);
  esp_http_client_config_t cfg = {};
  cfg.url = url;
  cfg.crt_bundle_attach = esp_crt_bundle_attach;
  cfg.timeout_ms = 20000;
  cfg.buffer_size = 4096;
  esp_http_client_handle_t c = esp_http_client_init(&cfg);
  if (!c) {
    snprintf(err, errLen, "Out of memory.");
    return false;
  }
  bool ok = false;
  size_t got = 0;
  if (esp_http_client_open(c, 0) != ESP_OK) {
    snprintf(err, errLen, "Could not reach %s.", url);
  } else {
    esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    if (status != 200) {
      snprintf(err, errLen, "The download failed (HTTP %d).", status);
    } else {
      int last = -1;
      while (got < ART_BLOB_SIZE) {
        size_t want = ART_BLOB_SIZE - got;
        int r = esp_http_client_read(c, (char *)ART_BLOB + got, want > 16384 ? 16384 : (int)want);
        if (r <= 0) break;
        got += r;
        int pct = (int)(got * 100 / ART_BLOB_SIZE);
        if (pct != last && progress) progress(last = pct);
      }
      if (got != ART_BLOB_SIZE) snprintf(err, errLen, "The download stopped at %u of %u bytes.", (unsigned)got, (unsigned)ART_BLOB_SIZE);
      else if (esp_rom_crc32_le(0, ART_BLOB, ART_BLOB_SIZE) != ART_BLOB_CRC) snprintf(err, errLen, "The download is damaged.");
      else ok = true;
    }
  }
  esp_http_client_cleanup(c);
  if (!ok) return false;

  // Keep a copy: on the SD card if there is one (a folder of our own), else in /int
  const char *dirs[] = {"/sd/comicchat", "/int/comicchat"};
  for (const char *d : dirs) {
    mkdir(d, 0777);  // fails harmlessly when it exists
    char path[64];
    snprintf(path, sizeof(path), "%s/art.bin", d);
    FILE *f = fopen(path, "wb");
    if (!f) continue;
    bool wrote = fwrite(ART_BLOB, 1, ART_BLOB_SIZE, f) == ART_BLOB_SIZE;
    wrote = fclose(f) == 0 && wrote;
    if (wrote) {
      printf("art: saved %s\n", path);
      return true;
    }
    remove(path);  // no half files
  }
  printf("art: could not save a copy; downloaded again next time\n");
  return true;
}
