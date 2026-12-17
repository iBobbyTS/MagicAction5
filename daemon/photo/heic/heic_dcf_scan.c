/* The stock name scanner (libdcam_fnm_ent2.so) classifies every file by its
 * extension string before it enters the DCF name tree. ".HEIC" is unknown
 * there: after a restart the tree had forgotten our photos and handed their
 * numbers out a second time. Only inside the two scanner classifiers does
 * ".HEIC" now compare equal to ".JPG", and the name-to-extension table gets
 * one of its unused slots. Every other caller sees stock behaviour. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __APPLE__
/* macOS has no dl_iterate_phdr; its build only serves the host predicates. */
struct dl_phdr_info { uintptr_t dlpi_addr; const char *dlpi_name; };
static int dl_iterate_phdr(int (*visit)(struct dl_phdr_info *, size_t, void *), void *data)
{
    (void)visit;
    (void)data;
    return 0;
}
#else
#include <link.h>
#endif
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "heic_dcf_scan.h"
#include "../../../gui/sha256.h"

#define IMAGE "/usr/lib/libdcam_fnm_ent2.so"
#define IMAGE_SHA "0c563816644441057a9fa0a63f0b1611541cbca7531e18c6779dd1066d43ccb5"
#define DISABLED "/run/magicaction5/dcf-heic-off"
#define EXPORT __attribute__((visibility("default"),noinline))
#define CALLER __builtin_extract_return_addr(__builtin_return_address(0))

/* Offsets are only read after the image hash matched. */
enum {
    MEDIA_TYPE_GET = 0x2feb0, MEDIA_TYPE_END = 0x30840,  /* DjiEntDCF_MediaTypeGet */
    EXT_BY_NAME = 0x54f60, EXT_BY_NAME_END = 0x55400,    /* static FileExtGetByFName */
    EXT_TABLE = 0x130030, EXT_TABLE_SLOT = 6,            /* fname_trans2_ext_table */
};
static const char heic[] = ".HEIC", jpg[] = ".JPG";

static struct { int (*cmp)(const char *, const char *, int); _Atomic uintptr_t base; } stock;
static _Atomic int state; /* 0 not bound yet, 1 active, -1 not this image */

int ml_heic_dcf_alias(const char *left, const char *right)
{
    return left && right && !strcasecmp(left, heic) && !strcmp(right, jpg);
}

int ml_heic_dcf_classifier(uintptr_t caller, uintptr_t base)
{
    uintptr_t where = caller - base;
    return base && ((where >= MEDIA_TYPE_GET && where < MEDIA_TYPE_END) ||
                    (where >= EXT_BY_NAME && where < EXT_BY_NAME_END));
}

static int find_image(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    (void)data;
    if (!info->dlpi_name || !strstr(info->dlpi_name, "libdcam_fnm_ent2.so"))
        return 0;
    stock.base = info->dlpi_addr;
    return 1;
}

/* Returns the new state. The stock image may be loaded after the first
 * call, so "not loaded yet" stays unbound and is retried. */
static int bind_scanner(void)
{
    int (*cmp)(const char *, const char *, int) = dlsym(RTLD_NEXT, "DjiEntDCF_StrCmp");
    char actual[65];
    if (!cmp)
        return atomic_store(&state, -1), -1;
    stock.cmp = cmp;
    stock.base = 0;
    dl_iterate_phdr(find_image, NULL);
    if (!stock.base)
        return 0;
    int result = -1;
    if (!access(IMAGE, R_OK) && !ac_sha256_file(IMAGE, actual) && !strcmp(actual, IMAGE_SHA)) {
        result = 1;
        if (access(DISABLED, F_OK)) {
            /* slot 6 is one of four unused entries that point at "" */
            const char **table = (const char **)(stock.base + EXT_TABLE);
            if (table[EXT_TABLE_SLOT] && !table[EXT_TABLE_SLOT][0])
                table[EXT_TABLE_SLOT] = heic;
        }
    }
    atomic_store(&state, result);
    return result;
}

EXPORT int DjiEntDCF_StrCmp(const char *left, const char *right, int length)
{
    int bound = atomic_load(&state);
    if (!bound)
        bound = bind_scanner();
    if (bound > 0 && stock.base && ml_heic_dcf_alias(left, right) &&
        ml_heic_dcf_classifier((uintptr_t)CALLER, atomic_load(&stock.base)))
        return stock.cmp(jpg, jpg, length);
    return stock.cmp ? stock.cmp(left, right, length) : left && right ? strcmp(left, right) : -1;
}
