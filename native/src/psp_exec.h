#ifndef PSP_EXEC_H
#define PSP_EXEC_H
/* 1 when the file or folder exists (libc stat) */
int psp_exists(const char *p);
/* Chain-loads `eboot` with argv[0..argc-1] (argv[0] = what the target sees as its own path). Returns only on
 * failure (< 0). own_eboot: our EBOOT path (kernel_functions.prx is looked up next to it first). log may be NULL. */
int psp_exec_eboot(const char *eboot, const char *const *argv, int argc, const char *own_eboot,
                   void (*log)(const char *));
#endif
