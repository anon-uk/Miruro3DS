#ifndef UPD_H
#define UPD_H
/* In-app updates: the latest GitHub release of Miruro3DS is checked in the background; when it
 * is newer than this build, its CIA can be downloaded to the SD card and installed through the
 * AM service (like FBI). The new version runs after the app is restarted. */
#include <stddef.h>

#define UPD_REPO "anon-uk/Miruro3DS"

enum { UPD_IDLE, UPD_CHECKING, UPD_LATEST, UPD_AVAILABLE, UPD_DOWNLOADING, UPD_INSTALLING, UPD_DONE, UPD_FAILED };

void upd_check(void);           /* start a check (does nothing while one runs) */
void upd_install(void);         /* download + install the version found (UPD_AVAILABLE) */
/* the state; ver gets the newest version ("0.4.2"), pct the download / install progress */
int upd_state(char *ver, size_t vcap, int *pct, char *err, size_t ecap);
void upd_exit(void);            /* wait for the thread (the app ends) */

/* "0.4.10" vs "0.4.9": <0, 0, >0 (a leading 'v' is skipped) */
int upd_cmp(const char *a, const char *b);
#endif
