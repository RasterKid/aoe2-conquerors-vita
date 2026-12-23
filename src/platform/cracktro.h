// src/platform/cracktro.h -- pre-game cracktro (RasterKid intro) shown before
// the runtime loads any game data. Implemented on Vita in cracktro_vita.cpp
// (direct CDRAM framebuffer, no sceGxm); a no-op on host/qemu builds.
#ifndef D2VITA_CRACKTRO_H
#define D2VITA_CRACKTRO_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CracktroConfig {
    const char *group_line;
    const char *presents_line1;
    const char *presents_line2;
    const char *presents_line3;
    const char *badge_text;
    const char *substack_url;
    float page_seconds;
} CracktroConfig;

// Runs the intro. X or START is the kill switch; reaching the end of the last
// page also ends it. On return, all cracktro memory is zeroed and freed and
// scanout is blacked out so the caller can proceed with the normal game boot.
void rasterkid_cracktro_run(const CracktroConfig *cfg);

#ifdef __cplusplus
}
#endif

#endif // D2VITA_CRACKTRO_H
