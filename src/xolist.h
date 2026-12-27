#ifndef CR_XOLIST_H
#define CR_XOLIST_H

#include <stddef.h>
#include <stdint.h>

#define CR_XOLIST_OFF 0x20A4690ul
#define CR_XOLIST_MAX 200

int cr_xolist_count(void);
int cr_xolist_ids(uint64_t *ids, int max);
int cr_xolist_find(uint64_t id, int *slot);
/* Returns 0 added, 1 already present, -1 error. */
int cr_xolist_add(uint64_t id, int *slot, char *err, size_t err_cap);
/* Only the last entry is removed, as in the probe code: the kernel reads the
   list without taking the lock, so this order is the safest. */
int cr_xolist_remove_last(uint64_t id, char *err, size_t err_cap);
/* Parse the program id from a SELF file (SELF headers + ELF headers, then the
   8-byte id aligned to 16). Returns 0 on success. */
int cr_self_program_id(const char *path, uint64_t *id, char *err, size_t err_cap);

#endif
