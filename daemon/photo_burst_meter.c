#define _GNU_SOURCE
#include "photo_burst_capture.h"
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#define CLIENT "/usr/lib/libqmmf_recorder_client.so"
#define SOURCE "/usr/lib/gstreamer-1.0/libgstdjiqmmfsrc.so"
#define NOTIFY "_ZN4qmmf8recorder22ServiceCallbackHandler18NotifyCameraResultEjRKN7android8hardware6camera6common4V1_06helper14CameraMetadataE"
#define FIND "_ZNK7android8hardware6camera6common4V1_06helper14CameraMetadata4findEj"
#define SOURCE_ANCHOR "_Z35gst_qmmf_context_update_local_propsP15_GstQmmfContextPN7android8hardware6camera6common4V1_06helper14CameraMetadataE"

enum {
    TYPE_INT32 = 1,
    TYPE_INT64 = 3,
    SENSOR_EXPOSURE_TIME = 0xe0000,
    VENDOR_TAG = 0x80000000u,
    CLIENT_NOTIFY = 0x1cd60,
    SOURCE_PROPS = 0x19cd0,
    SOURCE_LOOKUP_TAG = 0x16260,
};

struct metadata_entry {
    size_t index;
    uint32_t tag;
    uint8_t type;
    size_t count;
    const void *data;
};
_Static_assert(sizeof(struct metadata_entry) == 32 &&
               offsetof(struct metadata_entry, data) == 24, "AC204 metadata ABI");

typedef void (*notify_fn)(void *, unsigned, const void *);
typedef struct metadata_entry (*find_fn)(const void *, uint32_t);
typedef uint32_t (*lookup_fn)(const char *, const char *);

struct meter_tags {
    uint32_t target_iso, target_shutter, iso_range, shutter_range;
};

struct meter_sample {
    uint64_t nonce, time_ns, demand, actual_shutter;
};

static _Atomic(notify_fn) original;
static _Atomic(find_fn) find_entry;
static _Atomic uint64_t watched_nonce;
static pthread_mutex_t meter_lock = PTHREAD_MUTEX_INITIALIZER;
static struct meter_tags tags;
static struct meter_sample latest;
static uint64_t attempted_nonce;
static _Thread_local struct meter_sample shutter_meter;

static uint64_t now_ns(void)
{
    struct timespec clock;
    if (clock_gettime(CLOCK_MONOTONIC, &clock))
        return 0;
    return (uint64_t)clock.tv_sec * UINT64_C(1000000000) + (uint64_t)clock.tv_nsec;
}

static uintptr_t verified_base(const void *address, const char *path, uintptr_t offset)
{
    Dl_info info = {0};
    if (!address || !dladdr(address, &info) || !info.dli_fname ||
        strcmp(info.dli_fname, path) || (uintptr_t)address - (uintptr_t)info.dli_fbase != offset)
        return 0;
    return (uintptr_t)info.dli_fbase;
}

static void resolve_tags(uint64_t nonce)
{
    if (tags.target_iso || attempted_nonce == nonce)
        return;
    attempted_nonce = nonce;
    void *library = dlopen(SOURCE, RTLD_NOLOAD | RTLD_LAZY);
    if (!library)
        return;
    uintptr_t base = verified_base(dlsym(library, SOURCE_ANCHOR), SOURCE, SOURCE_PROPS);
    if (base) {
        const uint32_t entry[] = {0xd503233f, 0xd101c3ff, 0xd0000162, 0xa9037bfd};
        const void *routine = (const void *)(base + SOURCE_LOOKUP_TAG);
        if (memcmp(routine, entry, sizeof(entry))) {
            dlclose(library);
            return;
        }
        lookup_fn lookup = (lookup_fn)routine;
        const char section[] = "org.codeaurora.qcamera3.exposureEVSimulation";
        struct meter_tags found = {
            .target_iso = lookup(section, "proAutoModeDisplayISO"),
            .target_shutter = lookup(section, "proAutoModeDisplayET"),
            .iso_range = lookup("com.dji.camera", "DjiIsoRange"),
            .shutter_range = lookup("com.dji.camera", "DjiShutterRange"),
        };
        if (found.target_iso >= VENDOR_TAG && found.target_shutter >= VENDOR_TAG &&
            found.iso_range >= VENDOR_TAG && found.shutter_range >= VENDOR_TAG)
            tags = found;
    }
    dlclose(library);
}

static int64_t read_integer(find_fn find, const void *metadata, uint32_t tag,
                            uint8_t type, size_t count)
{
    if (!tag)
        return 0;
    struct metadata_entry entry = find(metadata, tag);
    if (entry.tag != tag || entry.type != type || entry.count != count || !entry.data)
        return 0;
    if (type == TYPE_INT32) {
        int32_t values[2];
        memcpy(values, entry.data, count * sizeof(*values));
        return values[0] > 0 && values[count - 1] >= values[0] ? values[count - 1] : 0;
    }
    int64_t values[2];
    memcpy(values, entry.data, count * sizeof(*values));
    return values[0] > 0 && values[count - 1] >= values[0] ? values[count - 1] : 0;
}

void ml_photo_burst_watch_meter(uint64_t nonce)
{
    atomic_store_explicit(&watched_nonce, nonce, memory_order_relaxed);
}

static void note_result(const void *metadata)
{
    uint64_t nonce = atomic_load_explicit(&watched_nonce, memory_order_relaxed);
    if (!nonce)
        return;
    uint64_t now = now_ns();
    if (now < nonce || now - nonce > UINT64_C(650000000)) {
        atomic_compare_exchange_strong(&watched_nonce, &nonce, 0);
        return;
    }

    find_fn find = atomic_load(&find_entry);
    if (!find || pthread_mutex_trylock(&meter_lock))
        return;
    resolve_tags(nonce);
    int64_t iso = read_integer(find, metadata, tags.target_iso, TYPE_INT32, 1);
    int64_t shutter = read_integer(find, metadata, tags.target_shutter, TYPE_INT64, 1);
    int64_t actual = read_integer(find, metadata, SENSOR_EXPOSURE_TIME, TYPE_INT64, 1);
    if (iso >= 50 && iso <= 204800 && shutter > 0 && shutter <= INT64_C(30000000000) &&
        actual > 0 && actual <= INT64_C(30000000000)) {
        latest = (struct meter_sample){nonce, now, (uint64_t)iso * shutter, (uint64_t)actual};
    }
    pthread_mutex_unlock(&meter_lock);
}

__attribute__((visibility("default"), noinline))
void ml_photo_meter_notify(void *, unsigned, const void *) __asm__(NOTIFY);
void ml_photo_meter_notify(void *handler, unsigned camera, const void *metadata)
{
    int saved = errno;
    notify_fn stock = atomic_load_explicit(&original, memory_order_acquire);
    if (!stock) {
        void *library = dlopen(CLIENT, RTLD_NOLOAD | RTLD_LAZY);
        stock = library ? (notify_fn)dlsym(library, NOTIFY) : (notify_fn)dlsym(RTLD_NEXT, NOTIFY);
        if (stock == ml_photo_meter_notify)
            stock = NULL;
        if (library && verified_base((const void *)stock, CLIENT, CLIENT_NOTIFY))
            atomic_store(&find_entry, (find_fn)dlsym(library, FIND));
        atomic_store_explicit(&original, stock, memory_order_release);
        if (library)
            dlclose(library);
    }
    if (camera == 0 && metadata)
        note_result(metadata);
    errno = saved;
    if (stock)
        stock(handler, camera, metadata);
}

void ml_photo_burst_latch_meter(void)
{
    shutter_meter = (struct meter_sample){0};
    uint64_t nonce = atomic_exchange_explicit(&watched_nonce, 0, memory_order_relaxed);
    uint64_t now = now_ns();
    if (!nonce || pthread_mutex_trylock(&meter_lock))
        return;
    struct meter_sample sample = latest;
    pthread_mutex_unlock(&meter_lock);
    /* Starting the native burst can clamp the same vendor metering tags that
     * report the demand during preview. Use the last pre-burst reading. */
    if (sample.nonce == nonce && now >= sample.time_ns &&
        now - sample.time_ns <= UINT64_C(350000000))
        shutter_meter = sample;
}

int ml_photo_burst_lacks_highlight_exposure(const void *capture_metadata)
{
    struct meter_sample sample = shutter_meter;
    find_fn find = atomic_load(&find_entry);
    if (!sample.nonce || !capture_metadata || !find || pthread_mutex_trylock(&meter_lock))
        return 0;
    struct meter_tags ids = tags;
    pthread_mutex_unlock(&meter_lock);

    int64_t iso = read_integer(find, capture_metadata, ids.iso_range, TYPE_INT32, 2);
    int64_t shutter = read_integer(find, capture_metadata, ids.shutter_range, TYPE_INT64, 2);
    if (iso < 100 || iso > 204800 || shutter < 10000000 || shutter > INT64_C(30000000000))
        return 0;
    /* DJI's display metadata gives the metering demand. Shift only when the
     * real shutter is near its limit and the demand is a full stop beyond
     * what this native burst can supply at its configured ISO and shutter. */
    return sample.actual_shutter * 100 >= (uint64_t)shutter * 85 &&
           sample.demand >= 2 * (uint64_t)iso * shutter;
}
