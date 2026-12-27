/* Copyright (C) 2026 the CheatRunner-ng contributors

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any later
version.

This program is distributed in the hope that it will be useful, but
WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, see <http://www.gnu.org/licenses/>. */

#include "gpu_dma.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <ps5/kernel.h>

#ifndef PROT_GPU_READ
#define PROT_GPU_READ   0x10
#endif
#ifndef PROT_GPU_WRITE
#define PROT_GPU_WRITE  0x20
#endif
#define PROT_GPU_RW     (PROT_READ | PROT_WRITE | PROT_GPU_READ | PROT_GPU_WRITE)

#define GPU_RECORDS_OFF 0x2EFA570ul
#define VMSPACE_VMID    0x1ec
#define VMSPACE_VM_PMAP 0x2e8
#define GPU_GC_SUBMIT   0xC0108102u
#define XFER_SIZE       0x10000u
#define XFER_MAX        0xF000u
#define XFER_MARK_OFF   0xF000u
#define CMD_SIZE        0x10000u
#define CMD_IB_OFF      0x1000u
#define ALIAS_MAP_LEN   0x200000u
#define ALIAS_MAP_ALIGN_LOG2 21
#define ALIAS_MAX       4096

extern unsigned long KERNEL_ADDRESS_DMAP_BASE;
extern int kernel_proc_getpaddr(pid_t pid, unsigned long vaddr,
                                unsigned long *paddr, unsigned long *plen);
extern int64_t sceKernelGetDirectMemorySize(void);
extern int sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
extern int sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);
extern int sceKernelReleaseDirectMemory(int64_t, size_t);

void cr_log(const char *fmt, ...);

struct gpu_leaf {
    uint64_t entry_kva;
    uint64_t old_leaf;
    uint64_t leaf_base;
    int      shift;
};

struct gpu_alias {
    uint64_t map_base;
    size_t   map_len;
    size_t   leaf_size;
    size_t   stride;      /* 8 PTE entries = one 64-byte cache line */
    size_t   next_off;
};

struct gpu_dma {
    int      gc_fd;
    int      buf_fd;
    int      alias_fd;
    uint8_t *xfer;
    uint8_t *cmd;
    void    *fallback_map;
    int      verbose;
    int64_t  fallback_phys;
    uint64_t root;
    int      vmid;
    uint32_t seq;
    int      fatal;
    struct gpu_alias aliases[ALIAS_MAX];
    int      alias_count;
};

static void glog(gpu_dma_t *g, const char *fmt, ...)
{
    if (!g || !g->verbose) return;
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    cr_log("%s", b);
}

void gpu_dma_set_verbose(gpu_dma_t *g, int on)
{
    if (g) g->verbose = on;
}

static void flush_range(const void *p, size_t n)
{
    const volatile uint8_t *b = (const volatile uint8_t *)p;
    for (size_t i = 0; i < n; i += 64)
        __asm__ volatile("clflush (%0)" ::"r"(b + i) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

static uint64_t leaf_pa_mask(int shift)
{
    uint64_t mask = (1ull << 52) - 1;          /* bits 0..51 */
    return mask & ~((1ull << shift) - 1);      /* keep bits shift..51 */
}

static int pte_is_rw(uint64_t e)
{
    return (e & 1ull) && (e & (1ull << 5)) && (e & (1ull << 6));
}

/* 0: found and writable, -1: not mapped/table not understood, -2: found but
   not writable by the GPU. */
static int gpu_walk_leaf(gpu_dma_t *g, uint64_t va, struct gpu_leaf *out)
{
    uint64_t t = g->root, e;
    for (int shift = 39; shift >= 21; shift -= 9) {
        uint64_t idx = (va >> shift) & 511;
        if (kernel_copyout(t + idx * 8, &e, 8)) return -1;
        if (!(e & 1ull)) return -1;
        if (e & (1ull << 54)) {                /* huge leaf (2 MiB / 1 GiB) */
            out->entry_kva = t + idx * 8;
            out->old_leaf = e;
            out->shift = shift;
            out->leaf_base = va & ~((1ull << shift) - 1);
            return pte_is_rw(e) ? 0 : -2;
        }
        uint64_t next = e & 0x0000FFFFFFFFFFC0ull;
        if (!next || next >= 0x1000000000ull) return -1;
        t = KERNEL_ADDRESS_DMAP_BASE + next;
    }
    /* last-level table: 64 KiB leaves at +0, or 8 KiB leaves at +0x800 when
       the 64 KiB entry has GPTE_MORE (bit 56). */
    uint64_t tbl = t;
    if (kernel_copyout(tbl + ((va >> 16) & 31) * 8, &e, 8)) return -1;
    if (!(e & 1ull)) return -1;
    if (e & (1ull << 56)) {
        uint64_t e8;
        uint64_t off = 0x800 + ((va >> 13) & 255) * 8;
        if (kernel_copyout(tbl + off, &e8, 8)) return -1;
        if (!(e8 & 1ull)) return -1;
        out->entry_kva = tbl + off;
        out->old_leaf = e8;
        out->shift = 13;
        out->leaf_base = va & ~0x1fffull;
        return pte_is_rw(e8) ? 0 : -2;
    }
    out->entry_kva = tbl + ((va >> 16) & 31) * 8;
    out->old_leaf = e;
    out->shift = 16;
    out->leaf_base = va & ~0xffffull;
    return pte_is_rw(e) ? 0 : -2;
}

static int read_own_gpu(gpu_dma_t *g)
{
    unsigned long proc = (unsigned long)kernel_get_proc(getpid());
    uint64_t vmspace = 0, rec[8] = {0};
    int vmid = -1;
    if (!proc || kernel_copyout(proc + KERNEL_OFFSET_PROC_P_VMSPACE, &vmspace, 8) ||
        kernel_copyout(vmspace + VMSPACE_VMID, &vmid, 4))
        return -1;
    if (vmid < 1 || vmid > 15) return -1;
    if (kernel_copyout(KERNEL_ADDRESS_DATA_BASE + GPU_RECORDS_OFF + (uint64_t)vmid * 0x100,
                       rec, sizeof rec))
        return -1;
    if ((int)rec[0] != vmid || rec[7] < 0xffff800000000000ull || (rec[7] & 0xfff))
        return -1;
    g->vmid = vmid;
    g->root = rec[7];
    return 0;
}

static int check_gpu_mapping(gpu_dma_t *g, uint64_t va, const char *name)
{
    unsigned long pa = 0, plen = 0;
    if (kernel_proc_getpaddr(getpid(), (unsigned long)va, &pa, &plen)) {
        cr_log("GPU mapping check %s 0x%llx: CPU paddr walk failed", name,
               (unsigned long long)va);
        return -1;
    }
    struct gpu_leaf leaf;
    int wr = gpu_walk_leaf(g, va, &leaf);
    if (wr != 0) {
        cr_log("GPU mapping check %s 0x%llx: walk failed (%d)", name,
               (unsigned long long)va, wr);
        return -1;
    }
    uint64_t in = ((uint64_t)1 << leaf.shift) - 1;
    uint64_t gphys = (leaf.old_leaf & leaf_pa_mask(leaf.shift)) | (va & in);
    uint64_t cphys = (uint64_t)pa;
    if ((gphys & ~in) != (cphys & ~in)) {
        cr_log("GPU mapping check %s 0x%llx: MISMATCH CPU phys 0x%llx GPU phys 0x%llx "
               "shift %d leaf 0x%016llx", name, (unsigned long long)va,
               (unsigned long long)cphys, (unsigned long long)gphys, leaf.shift,
               (unsigned long long)leaf.old_leaf);
        return -1;
    }
    glog(g, "GPU mapping check %s 0x%llx: OK phys 0x%llx shift %d leaf 0x%016llx",
         name, (unsigned long long)va, (unsigned long long)cphys, leaf.shift,
         (unsigned long long)leaf.old_leaf);
    return 0;
}

static void *map_shm(gpu_dma_t *g, int fd, size_t len, off_t off, int align_log2)
{
    (void)g;
    void *p = mmap(NULL, len, PROT_GPU_RW, MAP_SHARED | MAP_ALIGNED(align_log2), fd, off);
    if (p == MAP_FAILED) {
        cr_log("GPU shm mmap(%zu) failed: errno %d", len, errno);
        return NULL;
    }
    memset(p, 0, len);
    return p;
}

gpu_dma_t *gpu_dma_open(void)
{
    gpu_dma_t *g = (gpu_dma_t *)calloc(1, sizeof *g);
    if (!g) return NULL;
    g->gc_fd = g->buf_fd = g->alias_fd = -1;
    g->fallback_phys = -1;

    g->gc_fd = open("/dev/gc", O_RDWR);
    if (g->gc_fd < 0) {
        cr_log("GPU open /dev/gc failed: errno %d (%s)", errno, strerror(errno));
        free(g);
        return NULL;
    }
    cr_log("GPU open: /dev/gc fd %d", g->gc_fd);

    g->buf_fd = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0777);
    if (g->buf_fd < 0 || ftruncate(g->buf_fd, 2 * 0x10000) != 0) {
        cr_log("GPU shm_open(buf) failed: errno %d", errno);
        goto fail;
    }
    g->xfer = (uint8_t *)map_shm(g, g->buf_fd, XFER_SIZE, 0, 16);
    g->cmd = (uint8_t *)map_shm(g, g->buf_fd, CMD_SIZE, 0x10000, 16);
    if (!g->xfer || !g->cmd) goto fail;
    cr_log("GPU buffers: xfer 0x%llx, cmd 0x%llx", (unsigned long long)(uintptr_t)g->xfer,
           (unsigned long long)(uintptr_t)g->cmd);

    g->alias_fd = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0777);
    if (g->alias_fd < 0 || ftruncate(g->alias_fd, ALIAS_MAP_LEN) != 0) {
        cr_log("GPU shm_open(alias) failed: errno %d", errno);
        goto fail;
    }

    if (read_own_gpu(g) != 0) {
        /* Mapping GPU-visible memory normally creates the GPU address space.
           If the record is still empty, ask the direct-memory mapper to set it
           up; this is what the older GPU probes relied on. */
        void *map = NULL;
        int64_t phys = -1;
        if (!sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), 0x10000,
                                           0x4000, 12, &phys) &&
            !sceKernelMapDirectMemory(&map, 0x10000, PROT_GPU_RW, 0, phys, 0x4000)) {
            memset(map, 0, 0x10000);
            g->fallback_map = map;
            g->fallback_phys = phys;
            cr_log("GPU fallback direct memory: va 0x%llx phys 0x%llx",
                   (unsigned long long)(uintptr_t)map, (unsigned long long)phys);
        }
        if (read_own_gpu(g) != 0) {
            cr_log("GPU address space not found (no VMID/record)");
            goto fail;
        }
    }
    cr_log("GPU ready: vmid %d, root 0x%llx", g->vmid,
              (unsigned long long)g->root);
    check_gpu_mapping(g, (uint64_t)(uintptr_t)g->xfer, "xfer");
    check_gpu_mapping(g, (uint64_t)(uintptr_t)g->cmd, "cmd");
    return g;

fail:
    if (g->fallback_map) {
        munmap(g->fallback_map, 0x10000);
        sceKernelReleaseDirectMemory(g->fallback_phys, 0x10000);
    }
    if (g->cmd) munmap(g->cmd, CMD_SIZE);
    if (g->xfer) munmap(g->xfer, XFER_SIZE);
    if (g->alias_fd >= 0) close(g->alias_fd);
    if (g->buf_fd >= 0) close(g->buf_fd);
    if (g->gc_fd >= 0) close(g->gc_fd);
    free(g);
    return NULL;
}

void gpu_dma_close(gpu_dma_t *g)
{
    if (!g) return;
    if (g->fatal) {
        /* GPU may still hold the alias: do not free it under the engine. The
           process is about to exit, which releases the GPU address space. */
        return;
    }
    for (int i = 0; i < g->alias_count; i++)
        munmap((void *)(uintptr_t)g->aliases[i].map_base, g->aliases[i].map_len);
    if (g->fallback_map) {
        munmap(g->fallback_map, 0x10000);
        sceKernelReleaseDirectMemory(g->fallback_phys, 0x10000);
    }
    if (g->cmd) munmap(g->cmd, CMD_SIZE);
    if (g->xfer) munmap(g->xfer, XFER_SIZE);
    if (g->alias_fd >= 0) close(g->alias_fd);
    if (g->buf_fd >= 0) close(g->buf_fd);
    if (g->gc_fd >= 0) close(g->gc_fd);
    free(g);
}

void gpu_dma_reset(gpu_dma_t *g)
{
    if (!g || g->fatal) return;
    for (int i = 0; i < g->alias_count; i++)
        munmap((void *)(uintptr_t)g->aliases[i].map_base, g->aliases[i].map_len);
    g->alias_count = 0;
}

int gpu_dma_fatal(const gpu_dma_t *g)
{
    return !g || g->fatal;
}

static int alias_new(gpu_dma_t *g)
{
    if (g->alias_count >= ALIAS_MAX) {
        cr_log("GPU alias table full");
        return -1;
    }
    struct gpu_leaf leaf;
    memset(&leaf, 0, sizeof leaf);
    void *p = map_shm(g, g->alias_fd, ALIAS_MAP_LEN, 0, ALIAS_MAP_ALIGN_LOG2);
    if (!p) return -1;
    int wr = gpu_walk_leaf(g, (uint64_t)(uintptr_t)p, &leaf);
    if (wr != 0 || leaf.leaf_base != (uint64_t)(uintptr_t)p) {
        cr_log("GPU alias mapping 0x%llx: leaf walk failed (%d base 0x%llx)",
               (unsigned long long)(uintptr_t)p, wr, (unsigned long long)leaf.leaf_base);
        munmap(p, ALIAS_MAP_LEN);
        return -1;
    }
    size_t leaf_size = (size_t)1 << leaf.shift;
    size_t stride = leaf_size * 8;     /* one leaf per 64-byte PTE cache line */
    if (leaf.shift > 16 || stride > ALIAS_MAP_LEN) {
        cr_log("GPU alias leaf shift %d too large for cache-line pool", leaf.shift);
        munmap(p, ALIAS_MAP_LEN);
        return -1;
    }
    struct gpu_alias *a = &g->aliases[g->alias_count++];
    a->map_base = (uint64_t)(uintptr_t)p;
    a->map_len = ALIAS_MAP_LEN;
    a->leaf_size = leaf_size;
    a->stride = stride;
    a->next_off = 0;
    glog(g, "alias pool 0x%llx: leaf shift %d (size 0x%zx), stride 0x%zx, slots %zu",
         (unsigned long long)a->map_base, leaf.shift, leaf_size, stride,
         ALIAS_MAP_LEN / stride);
    return 0;
}

/* Take the next never-used GPU leaf, one per 64-byte PTE cache line, so the
   GPU's page-table cache cannot hold a stale entry for a leaf we rewrite. */
static int alias_next_leaf(gpu_dma_t *g, struct gpu_leaf *leaf, uint64_t *va)
{
    for (;;) {
        if (g->alias_count > 0) {
            struct gpu_alias *a = &g->aliases[g->alias_count - 1];
            if (a->next_off < a->map_len) {
                uint64_t v = a->map_base + a->next_off;
                if (gpu_walk_leaf(g, v, leaf) == 0 && leaf->leaf_base == v &&
                    ((size_t)1 << leaf->shift) == a->leaf_size) {
                    a->next_off += a->stride;
                    *va = v;
                    return 0;
                }
                cr_log("GPU alias leaf vanished at 0x%llx (shift %d base 0x%llx)",
                       (unsigned long long)v, leaf->shift, (unsigned long long)leaf->leaf_base);
                return -1;
            }
        }
        if (alias_new(g) != 0) return -1;
    }
}

static void build_cmd(gpu_dma_t *g, uint64_t src, uint64_t dst, uint32_t len,
                      uint64_t mark_va, uint32_t seq)
{
    uint32_t *w = (uint32_t *)(void *)g->cmd;
    size_t n = 0;
    w[n++] = 0xC0055000u;            /* PM4_TYPE3(DMA_DATA, 6) */
    w[n++] = 0x8C00C000u;            /* cache/sync bits used by 14.x ElNino */
    w[n++] = (uint32_t)src;
    w[n++] = (uint32_t)(src >> 32);
    w[n++] = (uint32_t)dst;
    w[n++] = (uint32_t)(dst >> 32);
    w[n++] = len & 0x3FFFFFFu;
    w[n++] = 0xC0033700u;            /* PM4_TYPE3(WRITE_DATA, 4) */
    w[n++] = (5u << 8) | (1u << 20); /* memory, wait for write */
    w[n++] = (uint32_t)mark_va;
    w[n++] = (uint32_t)(mark_va >> 32);
    w[n++] = seq;
    w[n++] = 0xC0001000u;            /* PM4_TYPE3(NOP, 1) */
    w[n++] = 0;
    uint32_t *ibd = (uint32_t *)(void *)(g->cmd + CMD_IB_OFF);
    uint64_t cmd_va = (uint64_t)(uintptr_t)g->cmd;
    ibd[0] = 0xC0023F00u;            /* IT_INDIRECT_BUFFER */
    ibd[1] = (uint32_t)cmd_va;
    ibd[2] = (uint32_t)(cmd_va >> 32);
    ibd[3] = (uint32_t)n;
    flush_range(g->cmd, n * 4);
    flush_range(g->cmd + CMD_IB_OFF, 16);
}

static int gpu_transfer(gpu_dma_t *g, pid_t pid, uint64_t va, void *buf,
                        size_t len, int is_write)
{
    if (!g || g->fatal) return -1;
    uint8_t *ub = (uint8_t *)buf;
    size_t done = 0;
    glog(g, "GPU %s start pid=%d va=0x%llx len=%zu", is_write ? "write" : "read",
         (int)pid, (unsigned long long)va, len);
    while (done < len) {
        unsigned long pa = 0, plen = 0;
        if (kernel_proc_getpaddr(pid, (unsigned long)(va + done), &pa, &plen) || !plen) {
            cr_log("GPU paddr walk failed at 0x%llx (pid %d)",
                   (unsigned long long)(va + done), (int)pid);
            return -1;
        }
        struct gpu_leaf leaf;
        uint64_t leaf_va = 0;
        if (alias_next_leaf(g, &leaf, &leaf_va) != 0) return -1;
        size_t lsize = (size_t)1 << leaf.shift;
        size_t poff = (size_t)(pa & (lsize - 1));
        size_t chunk = len - done;
        if (chunk > plen) chunk = plen;
        if (chunk > lsize - poff) chunk = lsize - poff;
        if (chunk > XFER_MAX) chunk = XFER_MAX;
        if (!chunk) {
            cr_log("GPU chunk length became zero at 0x%llx", (unsigned long long)(va + done));
            return -1;
        }
        glog(g, "GPU chunk va=0x%llx pa=0x%llx plen=0x%lx leaf_va=0x%llx shift=%d "
             "poff=0x%zx chunk=0x%zx", (unsigned long long)(va + done),
             (unsigned long long)pa, plen, (unsigned long long)leaf_va, leaf.shift, poff, chunk);

        uint64_t xfer_va = (uint64_t)(uintptr_t)g->xfer;
        uint64_t mark_va = xfer_va + XFER_MARK_OFF;
        volatile uint32_t *mark = (volatile uint32_t *)(void *)(g->xfer + XFER_MARK_OFF);
        if (is_write) {
            memcpy(g->xfer, ub + done, chunk);
            flush_range(g->xfer, chunk);
        }
        *mark = 0;
        flush_range((const void *)mark, 4);
        uint32_t seq = ++g->seq;
        if (!seq) seq = ++g->seq;

        uint64_t alias_va = leaf_va + poff;
        uint64_t pmask = leaf_pa_mask(leaf.shift);
        uint64_t new_leaf = (leaf.old_leaf & ~pmask) | ((uint64_t)pa & pmask);
        glog(g, "GPU PTE @0x%llx old=0x%016llx new=0x%016llx alias=0x%llx",
             (unsigned long long)leaf.entry_kva, (unsigned long long)leaf.old_leaf,
             (unsigned long long)new_leaf, (unsigned long long)alias_va);
        if (kernel_copyin(&new_leaf, leaf.entry_kva, 8)) {
            cr_log("GPU kernel_copyin PTE failed");
            return -1;
        }
        uint64_t chk = 0;
        if (kernel_copyout(leaf.entry_kva, &chk, 8) || chk != new_leaf) {
            cr_log("GPU PTE read-back mismatch: wrote 0x%016llx read 0x%016llx",
                   (unsigned long long)new_leaf, (unsigned long long)chk);
            g->fatal = 1;
            return -1;
        }
        if (is_write)
            build_cmd(g, xfer_va, alias_va, (uint32_t)chunk, mark_va, seq);
        else
            build_cmd(g, alias_va, xfer_va, (uint32_t)chunk, mark_va, seq);

        struct {
            uint32_t pipe_id;
            uint32_t count;
            uint64_t cmd_buf;
        } sub = { 0, 1, (uint64_t)(uintptr_t)(g->cmd + CMD_IB_OFF) };
        int rc = -1, ierr = 0;
        for (int attempt = 0; attempt < 3; attempt++) {
            errno = 0;
            rc = ioctl(g->gc_fd, GPU_GC_SUBMIT, &sub);
            ierr = errno;
            if (rc == 0) break;
            if (attempt < 2 && (ierr == 35 || ierr == 16 || ierr == 11)) {
                cr_log("GPU ioctl submit busy: rc %d errno %d (%s), retrying %d/2",
                       rc, ierr, strerror(ierr), attempt + 1);
                usleep(200000);
                continue;
            }
            break;
        }
        if (rc != 0) {
            cr_log("GPU ioctl submit failed: rc %d errno %d (%s)", rc, ierr, strerror(ierr));
            if (kernel_copyin(&leaf.old_leaf, leaf.entry_kva, 8)) {
                cr_log("GPU PTE restore failed after ioctl error");
                g->fatal = 1;
            } else {
                glog(g, "GPU PTE restored after ioctl error");
            }
            return -1;
        }
        glog(g, "GPU ioctl submit ok");
        int waited = 0;
        while (waited < 5000) {
            flush_range((const void *)mark, 4);
            if (*mark == seq) break;
            usleep(1000);
            waited++;
        }
        if (*mark != seq) {
            cr_log("GPU DMA marker timeout at 0x%llx after %d ms (mark=0x%x want 0x%x)",
                   (unsigned long long)(va + done), waited, (unsigned)*mark, seq);
            g->fatal = 1;       /* leave PTE alone; the process will exit */
            return -1;
        }
        glog(g, "GPU marker ok after %d ms", waited);
        if (kernel_copyin(&leaf.old_leaf, leaf.entry_kva, 8) ||
            kernel_copyout(leaf.entry_kva, &chk, 8) || chk != leaf.old_leaf) {
            cr_log("GPU PTE restore failed: wrote 0x%016llx read 0x%016llx",
                   (unsigned long long)leaf.old_leaf, (unsigned long long)chk);
            g->fatal = 1;
            return -1;
        }
        glog(g, "GPU PTE restored");
        if (!is_write) {
            flush_range(g->xfer, chunk);
            memcpy(ub + done, g->xfer, chunk);
        }
        done += chunk;
    }
    glog(g, "GPU %s done va=0x%llx len=%zu", is_write ? "write" : "read",
         (unsigned long long)va, len);
    return 0;
}

int gpu_dma_read_va(gpu_dma_t *g, pid_t pid, uint64_t va, void *buf, size_t len)
{
    return gpu_transfer(g, pid, va, buf, len, 0);
}

int gpu_dma_write_va(gpu_dma_t *g, pid_t pid, uint64_t va, const void *buf, size_t len)
{
    return gpu_transfer(g, pid, va, (void *)buf, len, 1);
}

int gpu_dma_page_xo(gpu_dma_t *g, pid_t pid, uint64_t va, int *is_xo)
{
    (void)g;
    const uint64_t PTE_V = 1, PTE_PS = 0x80, PTE_FRAME = 0xffffffffff000ull;
    const uint64_t PTE_XO = 1ull << 58;
    unsigned long proc = (unsigned long)kernel_get_proc(pid);
    uint64_t vmspace = 0, pmap = 0, pml4 = 0, cr3 = 0, pte = 0;
    if (!proc) return -1;
    if (kernel_copyout(proc + KERNEL_OFFSET_PROC_P_VMSPACE, &vmspace, 8) ||
        kernel_copyout(vmspace + VMSPACE_VM_PMAP, &pmap, 8) ||
        kernel_copyout(pmap + 0x20, &pml4, 8) ||
        kernel_copyout(pmap + 0x28, &cr3, 8))
        return -1;
    pte = cr3;
    for (int shift = 39; shift >= 12; shift -= 9) {
        uint64_t idx = (va >> shift) & 511;
        uint64_t at = pml4 - cr3 + (pte & PTE_FRAME) + idx * 8;
        if (kernel_copyout(at, &pte, 8)) return -1;
        if (!(pte & PTE_V)) return -1;
        if (shift == 12 || (shift < 39 && (pte & PTE_PS))) {
            *is_xo = (pte & PTE_XO) ? 1 : 0;
            return 0;
        }
    }
    return -1;
}
