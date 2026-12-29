#include "mem_backend.h"

#include <string.h>
#include <ps5/kernel.h>

#define VMSPACE_VM_PMAP 0x2e8
#define PTE_V     1ull
#define PTE_PS    0x80ull
#define PTE_FRAME 0xffffffffff000ull
#define PTE_XO    (1ull << 58)

extern unsigned long KERNEL_ADDRESS_DMAP_BASE;
extern int kernel_proc_getpaddr(pid_t pid, unsigned long vaddr,
                                unsigned long *paddr, unsigned long *plen);

static int walk_pte(pid_t pid, uint64_t va, uint64_t *pte_out, uint64_t *paddr_out)
{
    unsigned long proc = (unsigned long)kernel_get_proc(pid);
    uint64_t vmspace = 0, pml4 = 0, cr3 = 0, pte = 0;
    if (!proc) return -1;
    /* VMSPACE_VM_PMAP is the embedded struct pmap inside vmspace; its
       pm_pml4 and cr3-equivalent fields are at +0x20 and +0x28 (verified
       against the SDK's kernel_proc_getpaddr implementation). */
    if (kernel_copyout(proc + KERNEL_OFFSET_PROC_P_VMSPACE, &vmspace, 8) ||
        kernel_copyout(vmspace + VMSPACE_VM_PMAP + 0x20, &pml4, 8) ||
        kernel_copyout(vmspace + VMSPACE_VM_PMAP + 0x28, &cr3, 8))
        return -1;
    pte = cr3;
    for (int shift = 39; shift >= 12; shift -= 9) {
        uint64_t idx = (va >> shift) & 511;
        uint64_t at = pml4 - cr3 + (pte & PTE_FRAME) + idx * 8;
        if (kernel_copyout(at, &pte, 8)) return -1;
        if (!(pte & PTE_V)) return -1;
        if (shift == 12 || (shift < 39 && (pte & PTE_PS))) {
            *pte_out = pte;
            if (paddr_out) {
                uint64_t in = (1ull << shift) - 1;
                *paddr_out = (pte & PTE_FRAME & ~in) | (va & in);
            }
            return 0;
        }
    }
    return -1;
}

int cr_page_xo(pid_t pid, uint64_t va, int *is_xo)
{
    uint64_t pte = 0;
    if (walk_pte(pid, va, &pte, NULL) != 0) return -1;
    *is_xo = (pte & PTE_XO) ? 1 : 0;
    return 0;
}

int cr_kernel_phys(uint64_t va, uint64_t *paddr, uint64_t *pte_out)
{
    uint64_t pte = 0, pa = 0;
    if (walk_pte(0, va, &pte, &pa) != 0) return -1;
    if (paddr) *paddr = pa;
    if (pte_out) *pte_out = pte;
    return 0;
}

int cr_dmap_available(void)
{
    return KERNEL_ADDRESS_DMAP_BASE != 0;
}

/* 1 only when both the process mapping and the kernel direct map alias are
   readable and not execute-only. */
static int dmap_page_safe(pid_t pid, uint64_t va)
{
    uint64_t pte = 0, paddr = 0;
    if (!KERNEL_ADDRESS_DMAP_BASE) return 0;
    if (walk_pte(pid, va, &pte, &paddr) != 0) return 0;
    if (pte & PTE_XO) return 0;
    uint64_t dpte = 0;
    if (walk_pte(0, KERNEL_ADDRESS_DMAP_BASE + paddr, &dpte, NULL) != 0) return 0;
    if (dpte & PTE_XO) return 0;
    return 1;
}

static int dmap_transfer(pid_t pid, uint64_t va, void *buf, size_t len, int is_write)
{
    if (!KERNEL_ADDRESS_DMAP_BASE) return -1;
    uint8_t *ub = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        /* Refuse the whole chunk before touching any page of it if any page
           in the chunk is execute-only or cannot be verified. */
        size_t probe = len - done;
        if (probe > 0x4000) probe = 0x4000;
        for (size_t o = 0; o < probe; o += 0x1000) {
            if (!dmap_page_safe(pid, va + done + o)) return -1;
        }
        unsigned long pa = 0, plen = 0;
        if (kernel_proc_getpaddr(pid, (unsigned long)(va + done), &pa, &plen) || !plen)
            return -1;
        size_t chunk = len - done;
        if (chunk > plen) chunk = plen;
        if (chunk > probe) chunk = probe;
        if (!chunk) return -1;
        if (is_write) {
            if (kernel_copyin(ub + done, (intptr_t)(KERNEL_ADDRESS_DMAP_BASE + pa), chunk))
                return -1;
        } else {
            if (kernel_copyout((intptr_t)(KERNEL_ADDRESS_DMAP_BASE + pa), ub + done, chunk))
                return -1;
        }
        done += chunk;
    }
    return 0;
}

int cr_dmap_read(pid_t pid, uint64_t va, void *buf, size_t len)
{
    return dmap_transfer(pid, va, buf, len, 0);
}

int cr_dmap_write(pid_t pid, uint64_t va, const void *buf, size_t len)
{
    return dmap_transfer(pid, va, (void *)buf, len, 1);
}
