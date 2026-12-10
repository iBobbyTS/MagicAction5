/* Map camera rate aliases to the existing front and rear GUI choices. */
#define _GNU_SOURCE
#include "../daemon/video/frame_rate/integer_fps_rates.h"
#include <dlfcn.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int ml_prepare_fps_labels(int front)
{
    static const uint64_t stock[] = {
        1, 3, 5, 6, 8, 10, 11, 20, 24, 26, 19, 17, UINT32_MAX, 4, 7,
        9, 12, UINT32_MAX, UINT32_MAX, 23, 25, UINT32_MAX, UINT32_MAX,
        UINT32_MAX, 21, 18, UINT32_MAX, 14, 15
    };
    /* The executable hashes have already been checked by attach_extension.
     * Both camera-status delivery paths share this incoming enum map. */
    const uintptr_t callback = front ? 0x9ae9d0 : 0x9f2f90;
    const uintptr_t labels = front ? 0x3177a70 : 0x36d7e10;
    void *symbol = dlsym(RTLD_DEFAULT, "dji_gui_mw_on_video_format_changed");
    Dl_info image = {0};
    if (!symbol || !dladdr(symbol, &image) ||
        (uintptr_t)symbol - (uintptr_t)image.dli_fbase != callback)
        return 0;
    uint64_t *table = (void *)((uintptr_t)image.dli_fbase + labels);
    if (memcmp(table, stock, sizeof(stock)))
        return 0;
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0)
        return 0;
    uintptr_t page = (uintptr_t)table & ~((uintptr_t)page_size - 1);
    if ((uintptr_t)table - page + sizeof(stock) > (uintptr_t)page_size ||
        mprotect((void *)page, (size_t)page_size, PROT_READ | PROT_WRITE))
        return 0;
#define ML_FPS_LABEL(hz, full, group, fraction, exact, sensor, selector) \
    __atomic_store_n(&table[exact], stock[fraction], __ATOMIC_RELAXED);
    ML_FPS_RATES(ML_FPS_LABEL)
#undef ML_FPS_LABEL
    return mprotect((void *)page, (size_t)page_size, PROT_READ | PROT_EXEC) == 0;
}
