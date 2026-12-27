/* Host self-test for game_patch.c and patch_engine.c.
   Build: cc -Isrc tools/selftest.c src/game_patch.c src/patch_engine.c
   Run:   ./a.out ../ps-game-patch/patches/xml_prospero/xxxx.xml ...
*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "game_patch.h"
#include "patch_engine.h"

static char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    char *b = (char *)malloc((size_t)n + 1);
    if (!b) { fclose(f); return NULL; }
    if (fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    b[n] = '\0';
    fclose(f);
    if (len) *len = (size_t)n;
    return b;
}

typedef struct {
    uint8_t *mem;
    size_t   size;
    uint64_t base;
    uint64_t xo_lo, xo_hi;
    int      fail_write;
    int      fail_at;      /* write call number that fails, 0 none */
    int      write_calls;
} mock_t;

static int mock_ok(mock_t *m, uint64_t va, size_t len)
{
    return va >= m->base && len <= m->size && va - m->base <= m->size - len;
}
static int mock_read(void *ctx, uint64_t va, void *buf, size_t len)
{
    mock_t *m = (mock_t *)ctx;
    if (!mock_ok(m, va, len)) return -1;
    memcpy(buf, m->mem + (va - m->base), len);
    return 0;
}
static int mock_write(void *ctx, uint64_t va, const void *buf, size_t len)
{
    mock_t *m = (mock_t *)ctx;
    m->write_calls++;
    if (m->fail_at && m->write_calls == m->fail_at) return -1;
    if (!mock_ok(m, va, len)) return -1;
    memcpy(m->mem + (va - m->base), buf, len);
    return 0;
}
static int mock_xo(void *ctx, uint64_t va, int *xo)
{
    mock_t *m = (mock_t *)ctx;
    *xo = (va >= m->xo_lo && va < m->xo_hi);
    return 0;
}

static const char synthetic[] =
    "<Patch>\n"
    "<TitleID><ID>PPSA00001</ID><ID>PPSA00002</ID></TitleID>\n"
    "<!-- comment inside patch list -->\n"
    "<Metadata Title=\"Test\" Name=\"TestPatch\" Author=\"selftest\" AppVer=\"01.000.000\"\n"
    "          ImageBase=\"0x100000\" AppElf=\"eboot.bin\">\n"
    " <PatchList>\n"
    "  <Line Type=\"bytes32\" Address=\"0x103000\" Value=\"0x11223344\"/>\n"
    "  <Line Type=\"mask\" Address=\"aa bb ?? dd\" Value=\"9090\" Offset=\"+1\"/>\n"
    "  <Line Type=\"mask_jump32\" Address=\"de ad be ef\" Value=\"90 90\"\n"
    "        Target=\"cc cc cc cc cc cc cc cc cc cc\" Size=\"5\"/>\n"
    "  <Line Type=\"utf8\" Address=\"0x103100\" Value=\"hi\\n\"/>\n"
    " </PatchList>\n"
    "</Metadata>\n"
    "</Patch>\n";

static int synthetic_test(void)
{
    char *xml = strdup(synthetic);
    if (!xml) return 1;
    gp_strip_comments(xml);
    int fails = 0;
#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); fails++; } } while (0)
    CHECK(gp_count(xml) == 1);
    CHECK(gp_title_ok(xml, "PPSA00001") == 1);
    CHECK(gp_title_ok(xml, "ppsa00002") == 1);
    CHECK(gp_title_ok(xml, "PPSA09999") == 0);
    gp_meta_t m;
    CHECK(gp_meta(xml, 0, &m) == 0);
    CHECK(!strcmp(m.name, "TestPatch"));
    CHECK(!strcmp(m.app_ver, "01.000.000"));
    CHECK(m.has_imagebase && m.imagebase == 0x100000);
    CHECK(gp_version_ok(m.app_ver, "01.000.000", NULL) == 1);
    CHECK(gp_version_ok("01.000.000,01.001.000", "01.001.000", NULL) == 1);
    CHECK(gp_version_ok(m.app_ver, "01.002.000", NULL) == 0);
    CHECK(gp_version_ok("mask", "01.002.000", NULL) == 1);
    CHECK(gp_elf_ok("eboot.bin", "/app0/eboot.bin") == 1);
    CHECK(gp_elf_ok("tllr-boot.bin", "/app0/eboot.bin") == 0);
    CHECK(gp_elf_is_module("foo.sprx") == 1);
    char err[256];
    gp_line_t *lines = NULL;
    int n = gp_lines(xml, 0, &lines, err, sizeof err);
    if (n <= 0) { printf("FAIL gp_lines: %s\n", err); fails++; goto out; }
    CHECK(n == 4);

    mock_t mock;
    memset(&mock, 0, sizeof mock);
    mock.base = 0x100000;
    mock.size = 0x8000;
    mock.mem = (uint8_t *)calloc(1, mock.size);
    mock.xo_lo = 0x101000;
    mock.xo_hi = 0x102000;
    if (!mock.mem) { fails++; goto out; }
    memcpy(mock.mem + 0x1200, "\xaa\xbb\x11\xdd", 4);
    memcpy(mock.mem + 0x1300, "\xde\xad\xbe\xef\x90\x90\x90\x90", 8);
    memcpy(mock.mem + 0x1400, "\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc", 10);

    gp_mem_ops_t ops = { &mock, mock_read, mock_write, mock_xo };
    gp_plan_t plan;
    /* first: code writes refused without allow_code */
    CHECK(gp_plan_build(&ops, mock.base, mock.size, &m, lines, n, 0, NULL, NULL,
                        &plan, err, sizeof err) != 0);
    CHECK(strstr(err, "execute-only") != NULL);
    CHECK(gp_plan_build(&ops, mock.base, mock.size, &m, lines, n, 1, NULL, NULL,
                        &plan, err, sizeof err) == 0);
    gp_result_t res;
    CHECK(gp_plan_apply(&ops, &plan, 1, NULL, NULL, &res, err, sizeof err) == 0);
    CHECK(res.dry_run == 1 && mock.write_calls == 0);
    CHECK(gp_plan_apply(&ops, &plan, 0, NULL, NULL, &res, err, sizeof err) == 0);
    CHECK(res.writes == plan.count && !res.dry_run);
    const uint8_t *mm = mock.mem;
    CHECK(!memcmp(mm + 0x3000, "\x44\x33\x22\x11", 4));
    CHECK(mm[0x1201] == 0x90 && mm[0x1202] == 0x90);
    CHECK(mm[0x1300] == 0xe9);
    CHECK(mm[0x1400] == 0x90 && mm[0x1401] == 0x90 && mm[0x1402] == 0xe9);
    CHECK(mm[0x3100] == 'h' && mm[0x3101] == 'i' && mm[0x3102] == '\n' && mm[0x3103] == 0);

    /* rollback: fail the 2nd write and verify the first is restored */
    memset(mock.mem, 0, mock.size);
    memset(mock.mem + 0x3000, 0x55, 8);
    memcpy(mock.mem + 0x1200, "\xaa\xbb\x11\xdd", 4);
    memcpy(mock.mem + 0x1300, "\xde\xad\xbe\xef\x90\x90\x90\x90", 8);
    memcpy(mock.mem + 0x1400, "\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc", 10);
    mock.write_calls = 0;
    mock.fail_at = 2;
    gp_plan_free(&plan);
    CHECK(gp_plan_build(&ops, mock.base, mock.size, &m, lines, n, 1, NULL, NULL,
                        &plan, err, sizeof err) == 0);
    CHECK(gp_plan_apply(&ops, &plan, 0, NULL, NULL, &res, err, sizeof err) != 0);
    CHECK(mm[0x3000] == 0x55 && mm[0x3001] == 0x55);
    printf("synthetic: %d writes planned, %s\n", plan.count, fails ? "FAIL" : "PASS");
    gp_plan_free(&plan);
    free(mock.mem);
out:
    free(lines);
    free(xml);
    return fails ? 1 : 0;
}

int main(int argc, char **argv)
{
    int fails = synthetic_test();
    int files = 0, metas = 0, lines_total = 0;
    for (int i = 1; i < argc; i++) {
        size_t len = 0;
        char *xml = read_file(argv[i], &len);
        if (!xml) { printf("FAIL read %s\n", argv[i]); fails++; continue; }
        gp_strip_comments(xml);
        int c = gp_count(xml);
        if (c <= 0) { printf("FAIL %s: no Metadata\n", argv[i]); fails++; free(xml); continue; }
        files++;
        for (int j = 0; j < c; j++) {
            gp_meta_t m;
            char err[256];
            gp_line_t *ls = NULL;
            if (gp_meta(xml, j, &m) != 0) { printf("FAIL %s meta %d\n", argv[i], j); fails++; continue; }
            int n = gp_lines(xml, j, &ls, err, sizeof err);
            if (n <= 0) {
                printf("FAIL %s meta %d (%s): %s\n", argv[i], j, m.name, err);
                fails++;
            } else {
                metas++;
                lines_total += n;
            }
            free(ls);
        }
        printf("OK %s: %d Metadata\n", argv[i], c);
        free(xml);
    }
    printf("files=%d metas=%d lines=%d %s\n", files, metas, lines_total, fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
