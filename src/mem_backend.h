#ifndef CR_MEM_BACKEND_H
#define CR_MEM_BACKEND_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* Process page-table inspection and CPU/DMAP fallback memory access.
   On firmware 14.42 a page with the XO bit (bit 58) must never be read or
   written through the direct map: doing so traps the console. Both helpers
   check the process PTE (and, for DMAP, also the direct-map PTE) before
   touching the physical page. */

int cr_page_xo(pid_t pid, uint64_t va, int *is_xo);
int cr_kernel_phys(uint64_t va, uint64_t *paddr, uint64_t *pte_out);
int cr_dmap_available(void);
int cr_dmap_read(pid_t pid, uint64_t va, void *buf, size_t len);
int cr_dmap_write(pid_t pid, uint64_t va, const void *buf, size_t len);

#endif
