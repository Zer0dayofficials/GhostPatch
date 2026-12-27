#ifndef CR_TARGET_H
#define CR_TARGET_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct {
    pid_t    pid;
    char     title[16];
    char     sandbox_dir[32];
    char     version[32];
    char     exe_path[512];
    uint64_t base;
    uint64_t size;
} cr_target_t;

/* Resolve the running game process, its sandbox mount, content version and
   main executable module. Returns 0 on success, -1 otherwise (err filled). */
int cr_target_resolve(cr_target_t *t, char *err, size_t err_cap);

/* Resolve the main executable module of a pid. Returns 0 on success. */
int cr_module_info(pid_t pid, uint64_t *base, uint64_t *size, char *path, size_t cap);

/* Find running process by comm (default "eboot.bin"). */
int cr_find_game_pid(pid_t *pid, const char *comm);

#endif
