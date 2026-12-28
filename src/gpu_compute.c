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

#include "gpu_compute.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>

#include <ps5/kernel.h>

#include "cr_log.h"

/* 14.42 GC ioctls (queue-create / privileged doorbell / queue-destroy /
   gfx-ring owner release, as used by GnmDriver's submit-done path). */
#define GC_IOCTL_QUEUE_CREATE   0xC0408121u
#define GC_IOCTL_QUEUE_DOORBELL 0xC010811Cu
#define GC_IOCTL_QUEUE_DESTROY  0xC00C810Eu
#define GC_IOCTL_GFX_RELEASE    0xC0048116u

/* Queue-create magic tuple table 1: resolves in-kernel to
   (me=2, pipe=3, queue=4, param=0x14). This hidden HQD slot is outside the
   regular Gnm MapComputeQueue pipe range (0..6) and is not the AGC user
   special queue tuple (2,3,5), so it is unlikely to collide with a running
   game's existing compute queue. */
#define GC_MAGIC1 0x0769c766u
#define GC_MAGIC2 0x72e8e3c1u
#define GC_MAGIC3 0xdb72af28u
#define GC_TOKEN  0xd245ed58u

#define GC_QUEUE_ME    2u
#define GC_QUEUE_PIPE  3u
#define GC_QUEUE_IDX   4u
#define GC_QUEUE_SLOT  ((GC_QUEUE_ME - 1u) * 32u + GC_QUEUE_PIPE * 8u + GC_QUEUE_IDX)

#define RING_CODE     0xcu                  /* 4096 dwords = 16 KiB */
#define RING_DWORDS   (1u << RING_CODE)
#define RING_BYTES    (RING_DWORDS * 4u)
#define RPTR_BYTES    0x1000u
#define EOP_BYTES     0x1000u
#define RING_OFF      0u
#define RPTR_OFF      (RING_OFF + RING_BYTES)
#define EOP_OFF       (RPTR_OFF + RPTR_BYTES)
#define SHM_USED      (EOP_OFF + EOP_BYTES)
/* Map one 64 KiB, 64 KiB-aligned shm window. The PS5 GPU-visible shm mmap
   path rejects the smaller 0x6000 MAP_ALIGNED(12) mapping with EINVAL, while
   64 KiB / MAP_ALIGNED(16) is the proven working geometry used by gpu_dma. */
#define SHM_BYTES     0x10000u
#define SHM_ALIGN_LOG2 16
_Static_assert(SHM_USED <= SHM_BYTES, "compute shm layout fits 64 KiB");

#define PROT_GPU_READ  0x10
#define PROT_GPU_WRITE 0x20
#define PROT_GPU_RW    (PROT_READ | PROT_WRITE | PROT_GPU_READ | PROT_GPU_WRITE)

/* FW 14.42 GC softc layout used only for diagnostics and to avoid leaving
   the game's queue-owner pointer overwritten by our queue create. The
   reported build number can vary within the 14.42 family (e.g. 0x14420001),
   so match the firmware family rather than one exact build stamp.
   Kernel addresses are expressed as offsets from KERNEL_ADDRESS_DATA_BASE
   so they remain valid if the kernel text/data base is slid at boot. The
   offsets come from the 14.42 image whose KERNEL_ADDRESS_DATA_BASE equals
   0xffffffff80ef0000. */
#define FW_1442                0x14420000u
#define FW_1442_MASK           0xffff0000u
#define GC_SOFTC_GLOBAL_OFF    0x27aa968ull /* 0xffffffff8369a968 */
#define GC_SOFTC_FALLBACK_OFF  0x2c90aa0ull /* 0xffffffff83b80aa0 */
#define GC_OWNER_OFF           0x41338ull
#define GC_GFX_OWNER_OFF       0x412b8ull
#define GC_CLIENT_SLOTS_OFF    0x411d8ull
#define GC_CTX_PID_OFF         0x2cull
#define GC_CTX_MAIN_FLAG_OFF   0x5b0ull
#define GC_CTX_CLAIM_FLAG_OFF  0x5b3ull
#define GC_CTX_QUEUE_BUSY_OFF  0x64ull
#define GC_CTX_QUEUE_TABLE_OFF 0x168ull

struct gpu_compute {
    int      fd;
    int      verbose;
    int      active;
    int      shm_fd;
    uint8_t *region;
    size_t   region_len;
    uint32_t *ring;
    volatile uint32_t *rptr;
    uint8_t *eop;
    uint64_t ring_va;
    uint64_t rptr_va;
    uint64_t eop_va;
    uint32_t wptr;
    uint32_t last_start;
    uint32_t last_dwords;
    uint64_t qobj;
    uint64_t softc;
    uint64_t ctx;
    int      have_softc;
    int      have_ctx;
    char     last_error[192];
};

struct gc_queue_create_arg {
    uint32_t magic1;
    uint32_t magic2;
    uint32_t magic3;
    uint32_t token;
    uint64_t ring_va;
    uint64_t rptr_va;
    uint64_t mmio_base;
    uint32_t ring_code;
    uint32_t flags;
    uint64_t eop_va;
    uint32_t eop_size;
    uint32_t reserved;
};

struct gc_queue_doorbell_arg {
    uint32_t dword0;
    uint32_t dword1;
    uint32_t dword2;
    uint32_t wptr;
};

struct gc_queue_destroy_arg {
    uint32_t magic1;
    uint32_t magic2;
    uint32_t magic3;
};

_Static_assert(sizeof(struct gc_queue_create_arg) == 0x40, "queue create arg size");
_Static_assert(sizeof(struct gc_queue_doorbell_arg) == 0x10, "doorbell arg size");
_Static_assert(sizeof(struct gc_queue_destroy_arg) == 0x0c, "queue destroy arg size");
_Static_assert(GC_QUEUE_SLOT == 60, "magic set1 queue slot");

struct owner_guard {
    int      armed;
    uint64_t softc;
    uint64_t old_owner;
};

static void qlog(gpu_compute_t *q, const char *fmt, ...)
{
    if (!q || !q->verbose) return;
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    cr_log("%s", b);
}

static void qerr(gpu_compute_t *q, const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    cr_log("%s", b);
    if (q) snprintf(q->last_error, sizeof q->last_error, "%s", b);
}

static void flush_range(const void *p, size_t n)
{
    if (!n) return;
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)p + n;
    for (; a < end; a += 64)
        __asm__ volatile("clflush (%0)" ::"r"(a) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

static int kread64(uint64_t addr, uint64_t *out)
{
    return kernel_copyout((intptr_t)addr, out, sizeof *out) == 0 ? 0 : -1;
}

static int kread32(uint64_t addr, uint32_t *out)
{
    return kernel_copyout((intptr_t)addr, out, sizeof *out) == 0 ? 0 : -1;
}

static int kread8(uint64_t addr, uint8_t *out)
{
    return kernel_copyout((intptr_t)addr, out, sizeof *out) == 0 ? 0 : -1;
}

static int kwrite64(uint64_t addr, uint64_t value)
{
    return kernel_copyin(&value, (intptr_t)addr, sizeof value) == 0 ? 0 : -1;
}

static int kernel_ptr_ok(uint64_t p)
{
    return (p >> 48) == 0xffffu;
}

static void owner_guard_begin(gpu_compute_t *q, struct owner_guard *g)
{
    memset(g, 0, sizeof *g);
    if (!q->have_softc) return;

    g->softc = q->softc;
    if (kread64(q->softc + GC_OWNER_OFF, &g->old_owner) != 0) return;
    g->armed = 1;

    /* A main-application context may only create/destroy queues while the
       softc owner is empty or itself. Temporarily clear the current owner so
       our privileged create/destroy is not silently turned into a no-op;
       owner_guard_end always puts the game's owner back. */
    if (g->old_owner) {
        if (kwrite64(q->softc + GC_OWNER_OFF, 0) == 0)
            qlog(q, "GPU compute: temporarily cleared GC owner 0x%llx",
                 (unsigned long long)g->old_owner);
        else
            qlog(q, "GPU compute: could not clear GC owner 0x%llx",
                 (unsigned long long)g->old_owner);
    }
}

static void owner_guard_end(gpu_compute_t *q, struct owner_guard *g)
{
    if (!g->armed) return;
    if (kwrite64(g->softc + GC_OWNER_OFF, g->old_owner) != 0)
        qerr(q, "GPU compute: failed to restore GC owner 0x%llx",
             (unsigned long long)g->old_owner);
    else
        qlog(q, "GPU compute: restored GC owner 0x%llx",
             (unsigned long long)g->old_owner);
}

static void discover_kernel_context(gpu_compute_t *q)
{
    uint32_t fw = kernel_get_fw_version();
    if ((fw & FW_1442_MASK) != FW_1442) {
        qlog(q, "GPU compute: fw 0x%08x is not 14.42; skipping softc owner guards",
             fw);
        return;
    }

    uint64_t data_base = (uint64_t)(uintptr_t)KERNEL_ADDRESS_DATA_BASE;
    uint64_t global_addr = data_base + GC_SOFTC_GLOBAL_OFF;
    uint64_t ptr = 0;
    if (kread64(global_addr, &ptr) == 0 && kernel_ptr_ok(ptr))
        q->softc = ptr;
    else
        q->softc = data_base + GC_SOFTC_FALLBACK_OFF;
    q->have_softc = 1;
    qlog(q, "GPU compute: data_base 0x%llx softc 0x%llx (global@0x%llx -> 0x%llx)",
         (unsigned long long)data_base, (unsigned long long)q->softc,
         (unsigned long long)global_addr, (unsigned long long)ptr);

    uint32_t pid = (uint32_t)getpid();
    for (unsigned i = 0; i < 6; i++) {
        uint64_t ctx = 0;
        if (kread64(q->softc + GC_CLIENT_SLOTS_OFF + i * 8u, &ctx) != 0 ||
            !kernel_ptr_ok(ctx))
            continue;
        uint32_t cpid = 0;
        if (kread32(ctx + GC_CTX_PID_OFF, &cpid) == 0 && cpid == pid) {
            q->ctx = ctx;
            q->have_ctx = 1;
            break;
        }
    }

    if (q->have_ctx) {
        uint32_t vmid = 0;
        uint8_t main_flag = 0, claim = 0;
        uint64_t owner = 0, gfx_owner = 0;
        (void)kread32(q->ctx, &vmid);
        (void)kread8(q->ctx + GC_CTX_MAIN_FLAG_OFF, &main_flag);
        (void)kread8(q->ctx + GC_CTX_CLAIM_FLAG_OFF, &claim);
        (void)kread64(q->softc + GC_OWNER_OFF, &owner);
        (void)kread64(q->softc + GC_GFX_OWNER_OFF, &gfx_owner);
        cr_log("GPU compute: ctx 0x%llx vmid %u main_flag %u claim %u "
               "gc_owner 0x%llx gfx_owner 0x%llx",
               (unsigned long long)q->ctx, vmid, main_flag, claim,
               (unsigned long long)owner, (unsigned long long)gfx_owner);
    } else {
        uint64_t gfx_owner = 0;
        uint64_t slots[6] = {0};
        (void)kread64(q->softc + GC_GFX_OWNER_OFF, &gfx_owner);
        for (unsigned i = 0; i < 6; i++)
            (void)kread64(q->softc + GC_CLIENT_SLOTS_OFF + i * 8u, &slots[i]);
        cr_log("GPU compute: own GC ctx not found (pid %d softc 0x%llx gfx_owner "
               "0x%llx slots %llx %llx %llx %llx %llx %llx)",
               (int)getpid(), (unsigned long long)q->softc,
               (unsigned long long)gfx_owner,
               (unsigned long long)slots[0], (unsigned long long)slots[1],
               (unsigned long long)slots[2], (unsigned long long)slots[3],
               (unsigned long long)slots[4], (unsigned long long)slots[5]);
    }
}

static int verify_queue_object(gpu_compute_t *q)
{
    if (!q->have_ctx) return 0;

    uint64_t table = 0, qobj = 0;
    if (kread64(q->ctx + GC_CTX_QUEUE_TABLE_OFF, &table) != 0 ||
        !kernel_ptr_ok(table) ||
        kread64(table + (uint64_t)GC_QUEUE_SLOT * 8u, &qobj) != 0 ||
        !kernel_ptr_ok(qobj)) {
        qerr(q, "GPU compute: create returned success but ctx queue slot %u is empty "
                "(queue-owner gate?)", GC_QUEUE_SLOT);
        return -1;
    }

    q->qobj = qobj;
    uint32_t busy = 0;
    (void)kread32(q->ctx + GC_CTX_QUEUE_BUSY_OFF + (uint64_t)GC_QUEUE_SLOT * 4u, &busy);
    qlog(q, "GPU compute: queue object 0x%llx busy=%u", (unsigned long long)qobj, busy);

    if (q->verbose) {
        uint64_t rptr = 0, ring = 0, eop = 0, db_base = 0;
        uint32_t code = 0, eop_code = 0, db_off = 0;
        (void)kread64(qobj + 0x38, &rptr);
        (void)kread64(qobj + 0x40, &ring);
        (void)kread64(qobj + 0x58, &eop);
        (void)kread64(qobj + 0x68, &db_base);
        (void)kread32(qobj + 0x48, &code);
        (void)kread32(qobj + 0x60, &eop_code);
        (void)kread32(qobj + 0x70, &db_off);
        qlog(q, "GPU compute: qobj ring=0x%llx code=%u rptr=0x%llx eop=0x%llx "
                "eop_code=%u doorbell_base=0x%llx doorbell_field=0x%x",
             (unsigned long long)ring, code, (unsigned long long)rptr,
             (unsigned long long)eop, eop_code, (unsigned long long)db_base, db_off);
    }
    return 0;
}

static int queue_destroy(gpu_compute_t *q);

/* Every stage-2 GC ioctl passes through gc own_gfx_ring (softc+0x412b8).
   GnmDriver releases that ownership right after submit with ioctl 0xC0048116
   (gc_imdone_main). Do the same after each of our queue ioctls so an idle
   payload can never leave a game sleeping in "other process uses gfx". */
static void release_gfx_owner(gpu_compute_t *q)
{
    if (!q || !q->have_softc || !q->have_ctx) return;
    uint64_t owner = 0;
    if (kread64(q->softc + GC_GFX_OWNER_OFF, &owner) != 0) return;
    if (owner != q->ctx) {
        qlog(q, "GPU compute: not gfx owner before release (owner 0x%llx)",
             (unsigned long long)owner);
        return;
    }

    uint32_t arg = 0;
    errno = 0;
    int rc = ioctl(q->fd, GC_IOCTL_GFX_RELEASE, &arg);
    int ierr = errno;
    uint64_t after = 0;
    (void)kread64(q->softc + GC_GFX_OWNER_OFF, &after);
    if (rc != 0) {
        qerr(q, "GPU compute: gfx owner release failed: rc=%d errno=%d (%s) "
                "owner=0x%llx", rc, ierr, strerror(ierr),
             (unsigned long long)after);
    } else if (after == q->ctx) {
        qerr(q, "GPU compute: gfx owner 0x%llx did not clear after release",
             (unsigned long long)after);
    } else {
        qlog(q, "GPU compute: released gfx owner 0x%llx -> 0x%llx",
             (unsigned long long)owner, (unsigned long long)after);
    }
}

static int queue_create(gpu_compute_t *q)
{
    struct owner_guard og;
    owner_guard_begin(q, &og);

    struct gc_queue_create_arg arg;
    memset(&arg, 0, sizeof arg);
    arg.magic1 = GC_MAGIC1;
    arg.magic2 = GC_MAGIC2;
    arg.magic3 = GC_MAGIC3;
    arg.token = GC_TOKEN;
    arg.ring_va = q->ring_va;
    arg.rptr_va = q->rptr_va;
    arg.mmio_base = 0;
    arg.ring_code = RING_CODE;
    arg.flags = 0;
    arg.eop_va = q->eop_va;
    arg.eop_size = EOP_BYTES;

    errno = 0;
    int rc = ioctl(q->fd, GC_IOCTL_QUEUE_CREATE, &arg);
    int ierr = errno;
    owner_guard_end(q, &og);
    if (!q->have_ctx && q->have_softc) {
        /* The queue ioctl's generic entry path just claimed the GC gfx-ring
           owner for our context. Recover our kernel ctx pointer from it if the
           client-slot scan above did not find it, so we can release the owner
           immediately below and read our queue table. */
        uint64_t owner = 0;
        if (kread64(q->softc + GC_GFX_OWNER_OFF, &owner) == 0 &&
            kernel_ptr_ok(owner)) {
            uint32_t cpid = 0;
            (void)kread32(owner + GC_CTX_PID_OFF, &cpid);
            q->ctx = owner;
            q->have_ctx = 1;
            cr_log("GPU compute: adopted ctx 0x%llx (pid %u) from gfx owner",
                   (unsigned long long)owner, cpid);
        }
    }
    release_gfx_owner(q);

    if (rc != 0) {
        qerr(q, "GPU compute: queue create ioctl failed: rc=%d errno=%d (%s)",
             rc, ierr, strerror(ierr));
        return -1;
    }

    q->active = 1;
    q->wptr = 0;
    q->last_start = 0;
    q->last_dwords = 0;
    if (verify_queue_object(q) != 0) {
        (void)queue_destroy(q);
        return -1;
    }

    cr_log("GPU compute: queue ready (magic set1 -> me=%u pipe=%u queue=%u slot=%u) "
           "ring=0x%llx rptr=0x%llx eop=0x%llx",
           GC_QUEUE_ME, GC_QUEUE_PIPE, GC_QUEUE_IDX, GC_QUEUE_SLOT,
           (unsigned long long)q->ring_va, (unsigned long long)q->rptr_va,
           (unsigned long long)q->eop_va);
    return 0;
}

static int queue_destroy(gpu_compute_t *q)
{
    struct gc_queue_destroy_arg arg = { GC_MAGIC1, GC_MAGIC2, GC_MAGIC3 };
    struct owner_guard og;
    owner_guard_begin(q, &og);
    errno = 0;
    int rc = ioctl(q->fd, GC_IOCTL_QUEUE_DESTROY, &arg);
    int ierr = errno;
    owner_guard_end(q, &og);
    release_gfx_owner(q);
    q->active = 0;
    q->qobj = 0;
    if (rc != 0) {
        qerr(q, "GPU compute: queue destroy ioctl failed: rc=%d errno=%d (%s)",
             rc, ierr, strerror(ierr));
        return -1;
    }
    return 0;
}

static int queue_reset_ring(gpu_compute_t *q)
{
    qlog(q, "GPU compute: resetting queue ring at wptr=%u", q->wptr);
    if (q->active)
        (void)queue_destroy(q);

    memset((void *)q->ring, 0, RING_BYTES);
    memset((void *)q->rptr, 0, RPTR_BYTES);
    memset(q->eop, 0, EOP_BYTES);
    flush_range(q->ring, RING_BYTES);
    flush_range((const void *)q->rptr, RPTR_BYTES);
    flush_range(q->eop, EOP_BYTES);
    q->wptr = 0;

    return queue_create(q);
}

gpu_compute_t *gpu_compute_open(int gc_fd, int verbose,
                                gpu_compute_check_va_fn check_va, void *check_ud)
{
    if (gc_fd < 0) return NULL;

    gpu_compute_t *q = (gpu_compute_t *)calloc(1, sizeof *q);
    if (!q) return NULL;
    q->fd = gc_fd;
    q->verbose = verbose;
    q->shm_fd = -1;

    q->shm_fd = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0777);
    if (q->shm_fd < 0 || ftruncate(q->shm_fd, (off_t)SHM_BYTES) != 0) {
        qerr(q, "GPU compute: shm setup failed: errno %d (%s)", errno, strerror(errno));
        gpu_compute_close(q);
        return NULL;
    }

    q->region = (uint8_t *)mmap(NULL, SHM_BYTES, PROT_GPU_RW,
                                MAP_SHARED | MAP_ALIGNED(SHM_ALIGN_LOG2),
                                q->shm_fd, 0);
    if (q->region == MAP_FAILED) {
        q->region = NULL;
        qerr(q, "GPU compute: shm mmap(0x%x align 2^%d) failed: errno %d (%s)",
             SHM_BYTES, SHM_ALIGN_LOG2, errno, strerror(errno));
        gpu_compute_close(q);
        return NULL;
    }
    q->region_len = SHM_BYTES;
    memset(q->region, 0, SHM_BYTES);
    flush_range(q->region, SHM_USED);

    q->ring = (uint32_t *)(void *)(q->region + RING_OFF);
    q->rptr = (volatile uint32_t *)(void *)(q->region + RPTR_OFF);
    q->eop = q->region + EOP_OFF;
    q->ring_va = (uint64_t)(uintptr_t)q->ring;
    q->rptr_va = (uint64_t)(uintptr_t)q->rptr;
    q->eop_va = (uint64_t)(uintptr_t)q->eop;

    if ((q->ring_va & 0xff) != 0 || (q->rptr_va & 0x3f) != 0 || (q->eop_va & 0xff) != 0) {
        qerr(q, "GPU compute: bad buffer alignments ring=0x%llx rptr=0x%llx eop=0x%llx",
             (unsigned long long)q->ring_va, (unsigned long long)q->rptr_va,
             (unsigned long long)q->eop_va);
        gpu_compute_close(q);
        return NULL;
    }

    if (check_va) {
        if (check_va(check_ud, q->ring_va, "compute ring") != 0 ||
            check_va(check_ud, q->rptr_va, "compute rptr") != 0 ||
            check_va(check_ud, q->eop_va, "compute eop") != 0) {
            qerr(q, "GPU compute: GPU mapping check failed; not creating queue");
            gpu_compute_close(q);
            return NULL;
        }
    }

    discover_kernel_context(q);

    if (queue_create(q) != 0) {
        gpu_compute_close(q);
        return NULL;
    }

    return q;
}

void gpu_compute_close(gpu_compute_t *q)
{
    if (!q) return;
    if (q->active)
        (void)queue_destroy(q);
    if (q->region && q->region != MAP_FAILED)
        munmap(q->region, q->region_len);
    if (q->shm_fd >= 0)
        close(q->shm_fd);
    free(q);
}

void gpu_compute_set_verbose(gpu_compute_t *q, int on)
{
    if (q) q->verbose = on;
}

int gpu_compute_ready(const gpu_compute_t *q)
{
    return q && q->active && q->ring != NULL;
}

const char *gpu_compute_last_error(const gpu_compute_t *q)
{
    if (!q || !q->last_error[0]) return "no error";
    return q->last_error;
}

int gpu_compute_submit(gpu_compute_t *q, const uint32_t *pm4, size_t dwords)
{
    if (!q || !q->active || !q->ring || !pm4 || dwords == 0 || dwords >= RING_DWORDS) {
        if (q) qerr(q, "GPU compute: invalid submit state/request");
        return -1;
    }

    if ((size_t)q->wptr + dwords >= RING_DWORDS) {
        if (queue_reset_ring(q) != 0)
            return -1;
    }

    if ((size_t)q->wptr + dwords >= RING_DWORDS) {
        qerr(q, "GPU compute: ring full after reset (wptr=%u dwords=%zu)",
             q->wptr, dwords);
        return -1;
    }

    uint32_t start = q->wptr;
    memcpy((void *)(q->ring + start), pm4, dwords * sizeof(uint32_t));
    flush_range(q->ring + start, dwords * sizeof(uint32_t));

    uint32_t next_wptr = start + (uint32_t)dwords;
    struct gc_queue_doorbell_arg db = { GC_MAGIC1, GC_MAGIC2, GC_MAGIC3, next_wptr };

    errno = 0;
    int rc = ioctl(q->fd, GC_IOCTL_QUEUE_DOORBELL, &db);
    int ierr = errno;
    release_gfx_owner(q);
    if (rc != 0) {
        qerr(q, "GPU compute: doorbell ioctl failed: ring[%u..%u) rc=%d errno=%d (%s)",
             start, next_wptr, rc, ierr, strerror(ierr));
        return -1;
    }

    q->wptr = next_wptr;
    q->last_start = start;
    q->last_dwords = (uint32_t)dwords;
    qlog(q, "GPU compute: doorbell ok ring[%u..%u) wptr=%u",
         start, next_wptr, q->wptr);
    return 0;
}

void gpu_compute_dump(const gpu_compute_t *q)
{
    if (!q) return;
    uint32_t rptr = q->rptr ? *q->rptr : 0;
    uint32_t q_active = 0xffffffffu;
    if (q->qobj)
        (void)kread32(q->qobj + 0x80, &q_active);
    cr_log("GPU compute diag: active=%d wptr=%u last=[%u..%u) rptr_report=0x%x "
           "qobj=0x%llx q_active=%u err=%s",
           q->active, q->wptr, q->last_start, q->last_start + q->last_dwords,
           rptr, (unsigned long long)q->qobj, q_active, gpu_compute_last_error(q));

    uint32_t start = q->last_start, count = q->last_dwords;
    if (q->ring && count && start + count <= RING_DWORDS) {
        char line[384];
        size_t off = 0;
        off += (size_t)snprintf(line + off, sizeof line - off, "GPU compute ring[%u]:", start);
        for (uint32_t i = 0; i < count && i < 16 && off + 10 < sizeof line; i++)
            off += (size_t)snprintf(line + off, sizeof line - off, " %08x",
                                    q->ring[start + i]);
        cr_log("%s", line);
    }
}
