#pragma once
#ifdef __cplusplus
extern "C" {
#endif
// Write /int/apps/<slug>/ (metadata.json, icons) when the app has no folder of its own, see selfreg.c
void selfreg(const char* slug);
#ifdef __cplusplus
}
#endif
