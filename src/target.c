#include "target.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <ps5/kernel.h>

#define CR_SANDBOX "/mnt/sandbox/pfsmnt"

typedef struct {
    uint64_t next;
    uint64_t path;
    uint64_t unknown0[2];
    uint32_t refcount;
    uint32_t pad;
    uint64_t handle;
    uint64_t mapbase;
    uint64_t mapsize;
} dynlib_head_t;

int cr_find_game_pid(pid_t *out, const char *comm)
{
    if (!comm || !comm[0]) comm = "eboot.bin";
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    size_t n = 0;
    if (sysctl(mib, 4, NULL, &n, NULL, 0) != 0 || n == 0) return -1;
    uint8_t *buf = (uint8_t *)malloc(n + 0x4000);
    if (!buf) return -1;
    n += 0x4000;
    if (sysctl(mib, 4, buf, &n, NULL, 0) != 0) { free(buf); return -1; }
    int found = -1;
    for (uint8_t *p = buf; p + 480 < buf + n; ) {
        struct kinfo_proc *ki = (struct kinfo_proc *)p;
        if (ki->ki_structsize <= 0) break;
        if (ki->ki_pid > 0 && !strcasecmp(ki->ki_comm, comm)) {
            found = ki->ki_pid;
            break;
        }
        p += ki->ki_structsize;
    }
    free(buf);
    if (found <= 0) return -1;
    *out = (pid_t)found;
    return 0;
}

int cr_module_info(pid_t pid, uint64_t *base, uint64_t *size, char *path, size_t cap)
{
    if (path && cap) path[0] = '\0';
    unsigned long kproc = (unsigned long)kernel_get_proc(pid);
    uint64_t obj = 0;
    if (!kproc || kernel_copyout(kproc + 0x3e8, &obj, 8) || !obj) return -1;
    int fallback = 0;
    uint64_t fb_base = 0, fb_size = 0;
    char fb_path[256] = "";
    for (int guard = 0; guard < 1024; guard++) {
        if (kernel_copyout(obj, &obj, 8) || !obj) break;
        dynlib_head_t h;
        if (kernel_copyout(obj, &h, sizeof h)) break;
        char pth[256] = "";
        if (h.path) kernel_copyout(h.path, pth, sizeof pth - 1);
        pth[sizeof pth - 1] = '\0';
        const char *bn = strrchr(pth, '/');
        bn = bn ? bn + 1 : pth;
        if (h.handle == 0) {
            *base = h.mapbase;
            *size = h.mapsize;
            if (path && cap) snprintf(path, cap, "%s", pth);
            return h.mapbase && h.mapsize ? 0 : -1;
        }
        if (!fallback && (!strcasecmp(bn, "eboot.bin") || !strcasecmp(bn, "tllr-boot.bin"))) {
            fallback = 1;
            fb_base = h.mapbase;
            fb_size = h.mapsize;
            snprintf(fb_path, sizeof fb_path, "%s", pth);
        }
    }
    if (fallback && fb_base && fb_size) {
        *base = fb_base;
        *size = fb_size;
        if (path && cap) snprintf(path, cap, "%s", fb_path);
        return 0;
    }
    return -1;
}

static int json_field(const char *path, const char *key, char *out, size_t cap)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char buf[16384];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    if (!n) return -1;
    buf[n] = '\0';
    char needle[64];
    snprintf(needle, sizeof needle, "\"%s\"", key);
    char *p = strstr(buf, needle);
    if (!p) return -1;
    p += strlen(needle);
    while (*p == ' ' || *p == '\t' || *p == ':' || *p == '\n' || *p == '\r') p++;
    if (*p != '"') return -1;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < cap) out[i++] = *p++;
    out[i] = '\0';
    return i ? 0 : -1;
}

static int find_sandbox_dir(char *dir, size_t cap)
{
    DIR *d = opendir(CR_SANDBOX);
    if (!d) return -1;
    struct dirent *e;
    int rc = -1;
    while ((e = readdir(d))) {
        size_t len = strlen(e->d_name);
        if (len != 14 || strcmp(e->d_name + 9, "-app0")) continue;
        if (strncmp(e->d_name, "PPSA", 4) && strncmp(e->d_name, "CUSA", 4)) continue;
        snprintf(dir, cap, "%s", e->d_name);
        rc = 0;
        break;
    }
    closedir(d);
    return rc;
}

static int read_version(const char *dir, const char *title, char *out, size_t cap)
{
    char p[320];
    snprintf(p, sizeof p, CR_SANDBOX "/%s/sce_sys/param.json", dir);
    if (json_field(p, "contentVersion", out, cap) == 0) return 0;
    snprintf(p, sizeof p, "/system_data/priv/appmeta/%s/param.json", title);
    if (json_field(p, "contentVersion", out, cap) == 0) return 0;
    snprintf(p, sizeof p, "/user/appmeta/%s/param.json", title);
    if (json_field(p, "contentVersion", out, cap) == 0) return 0;
    out[0] = '\0';
    return -1;
}

int cr_target_resolve(cr_target_t *t, char *err, size_t err_cap)
{
    memset(t, 0, sizeof *t);
    if (cr_find_game_pid(&t->pid, "eboot.bin") != 0) {
        snprintf(err, err_cap, "no running game (eboot.bin)");
        return -1;
    }
    if (find_sandbox_dir(t->sandbox_dir, sizeof t->sandbox_dir) != 0) {
        snprintf(err, err_cap, "game process found but no pfsmnt app0 mount");
        return -1;
    }
    memcpy(t->title, t->sandbox_dir, 9);
    t->title[9] = '\0';
    read_version(t->sandbox_dir, t->title, t->version, sizeof t->version);
    char modpath[256] = "";
    if (cr_module_info(t->pid, &t->base, &t->size, modpath, sizeof modpath) != 0) {
        snprintf(err, err_cap, "cannot resolve game module 0");
        return -1;
    }
    if (modpath[0]) snprintf(t->exe_path, sizeof t->exe_path, "%s", modpath);
    else snprintf(t->exe_path, sizeof t->exe_path, CR_SANDBOX "/%s/eboot.bin", t->sandbox_dir);
    return 0;
}
