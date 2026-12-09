/* Keep CamX plane padding in the one DMA buffer borrowed by the still worker. */
#define _GNU_SOURCE
#include "heif_direct_qmmf.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define MEMORY "/usr/lib/libqmmf_memory_interface.so"
#define GBM "/usr/lib/libgbm.so"
#define ALLOCATE "_ZN9GBMDevice11AllocBufferERP16IBufferInterfaceiii13MemAllocFlagsPj"

enum {
    FLEXIBLE_420 = 0x23, SNAPSHOT_CPU_FLAGS = 0x300,
    GBM_NV21_ZSL = 0x5000000f, GBM_IMPORT_MODIFIER = 0x5504,
};

struct gbm_import {
    uint32_t width, height, format, fd_count;
    int fds[4], strides[4], offsets[4];
    uint64_t modifier;
};

struct csl_native_handle {
    int version, fd_count, int_count;
    int data[];
};

typedef int (*allocator_fn)(void *, void **, int, int, int, unsigned, unsigned *);
typedef void (*gbm_destructor)(void *, void *);

static void close_backing_fd(void *bo, void *data)
{
    (void)bo;
    close((int)(intptr_t)data - 1);
}

static int make_dma_buffer(size_t capacity)
{
    int heap = open("/dev/dma_heap/qcom,system", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (heap < 0)
        return -errno;
    struct dma_heap_allocation_data allocation = {.len = capacity, .fd_flags = O_RDWR | O_CLOEXEC};
    int result = ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &allocation) == 0 ? (int)allocation.fd : -errno;
    close(heap);
    return result;
}

static int allocate_still(void *device, void **output, unsigned *stride,
                          const struct ml_heif_direct_layout *layout)
{
    if (!device || !output || !stride)
        return -EINVAL;
    void *memory = dlopen(MEMORY, RTLD_NOLOAD | RTLD_NOW);
    void *gbm = dlopen(GBM, RTLD_NOLOAD | RTLD_NOW);
    int result = -ENOSYS;
    if (!memory || !gbm)
        goto done;

    void *(*device_handle)(void *) = dlsym(memory, "_Z20GetAllocDeviceHandleRK12IAllocDevice");
    int (*wrap)(void *, void **, void *, int) = dlsym(memory, "_ZN9GBMDevice12ImportBufferERP16IBufferInterfacePvi");
    void (*take)(void *, void *) = dlsym(memory, "_ZN9GBMBuffer15SetNativeHandleEP6gbm_bo");
    int (*release)(void *, void *) = dlsym(memory, "_ZN9GBMDevice10FreeBufferEP16IBufferInterface");
    const struct csl_native_handle *const *(*native_handle)(void **) = dlsym(memory, "_Z22GetGrallocBufferHandleRKP16IBufferInterface");
    void *(*import)(void *, unsigned, struct gbm_import *, unsigned) = dlsym(gbm, "gbm_bo_import");
    void (*destroy)(void *) = dlsym(gbm, "gbm_bo_destroy");
    void (*set_user_data)(void *, void *, gbm_destructor) = dlsym(gbm, "gbm_bo_set_user_data");
    unsigned (*get_stride)(void *, int) = dlsym(gbm, "gbm_bo_get_stride_for_plane");
    unsigned (*get_offset)(void *, int) = dlsym(gbm, "gbm_bo_get_offset");
    unsigned (*get_format)(void *) = dlsym(gbm, "gbm_bo_get_format");
    if (!device_handle || !wrap || !take || !release || !native_handle ||
        !import || !destroy || !set_user_data || !get_stride || !get_offset || !get_format)
        goto done;

    unsigned offset = layout->stride * layout->y_rows;
    unsigned capacity = offset + layout->stride * layout->uv_rows;
    int fd = make_dma_buffer(capacity);
    if (fd < 0) {
        result = fd;
        goto done;
    }
    struct gbm_import description = {
        .width = layout->width, .height = layout->height, .format = GBM_NV21_ZSL, .fd_count = 1,
        .fds = {fd, -1, -1, -1},
        .strides = {layout->stride, layout->stride}, .offsets = {0, offset},
    };
    void *bo = import(device_handle(device), GBM_IMPORT_MODIFIER, &description, 0);
    if (!bo) {
        close(fd);
        result = -ENOMEM;
        goto done;
    }
    set_user_data(bo, (void *)(intptr_t)(fd + 1), close_backing_fd);
    if (get_format(bo) != GBM_NV21_ZSL || get_stride(bo, 0) != layout->stride || get_stride(bo, 1) != layout->stride ||
        get_offset(bo, 0) || get_offset(bo, 1) != offset) {
        destroy(bo);
        result = -EINVAL;
        goto done;
    }
    void *wrapper = NULL;
    if (wrap(device, &wrapper, bo, -1) || !wrapper) {
        destroy(bo);
        result = -ENOMEM;
        goto done;
    }
    take(wrapper, bo);
    const struct csl_native_handle *const *ref = native_handle(&wrapper);
    const struct csl_native_handle *handle = ref ? *ref : NULL;
    struct stat backing, exported;
    if (!handle || handle->version != 12 || handle->fd_count != 2 || handle->int_count != 8 ||
        fstat(fd, &backing) || fstat(handle->data[0], &exported) || backing.st_ino != exported.st_ino ||
        backing.st_dev != exported.st_dev || lseek(handle->data[0], 0, SEEK_END) < capacity) {
        release(device, wrapper);
        result = -EINVAL;
        goto done;
    }
    *output = wrapper;
    *stride = layout->stride;
    result = 0;
done:
    if (gbm)
        dlclose(gbm);
    if (memory)
        dlclose(memory);
    return result;
}

__attribute__((visibility("default"), noinline))
int ml_flexible_snapshot_alloc(void *device, void **output, int width, int height, int format,
                               unsigned flags, unsigned *stride) __asm__(ALLOCATE);

int ml_heif_qmmf_allocator_matches(uintptr_t entry)
{
    return entry == (uintptr_t)ml_flexible_snapshot_alloc;
}

int ml_flexible_snapshot_alloc(void *device, void **output, int width, int height, int format,
                               unsigned flags, unsigned *stride)
{
    const struct ml_heif_direct_layout *layout = ml_heif_qmmf_allocation_layout();
    if (layout && width == layout->width && height == layout->height &&
        format == FLEXIBLE_420 && flags == SNAPSHOT_CPU_FLAGS) {
        Dl_info caller;
        const void *ret = __builtin_extract_return_addr(__builtin_return_address(0));
        if (dladdr(ret, &caller) && caller.dli_fname && !strcmp(caller.dli_fname, ML_HEIF_ADAPTOR)) {
            uintptr_t entry = (uintptr_t)ret - (uintptr_t)caller.dli_fbase;
            if (entry == 0x21280 || entry == 0x22d48)
                return allocate_still(device, output, stride, layout);
        }
    }
    allocator_fn stock = (allocator_fn)dlsym(RTLD_NEXT, ALLOCATE);
    if (!stock || stock == ml_flexible_snapshot_alloc)
        return -ENOSYS;
    return stock(device, output, width, height, format, flags, stride);
}
