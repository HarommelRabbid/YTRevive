#ifndef VITA_PLATFORM_H
#define VITA_PLATFORM_H
#include "../../core/ytc.h"
int vp_init(int heap_mb);        /* returns heap size in MB or <0 */
int vp_start_router(void);
/* runs ytc_handle on the router thread (big stack) and waits for it */
void vp_handle(const char *method, const char *url, const char *auth, const char *range, const char *body, int body_len,
               ytc_response *resp);
/* ytc_media_read on the media thread */
int vp_media_read(ytc_media *m, long long off, char *dst, int n);
#endif
