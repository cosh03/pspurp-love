/* Card-safe whole-file writes for saves / config (see cardfile.c). */
#ifndef CARDFILE_H
#define CARDFILE_H
#ifdef __cplusplus
extern "C" {
#endif
/* 1 = on the card now; 0 = deferred (kept in RAM, written by card_write_retry when the card is allowed); -1 = failed
 * (logged). path = full sceIo path. */
int card_write_file(const char *path, const void *data, int len);
/* main loop, every frame: polls the memory floor and, at most every 500 ms (force: now), writes deferred files */
void card_write_retry(int force);
/* the same, appended to the file (after any deferred write of it); 1 = on the card now */
int card_append_file(const char *path, const void *data, int len);
int card_write_pending(void);
/* the deferred contents of path (newer than the file on the card; not for a deferred append), or NULL */
const char *card_pending_data(const char *path, int *len);
#ifdef __cplusplus
}
#endif
#endif
