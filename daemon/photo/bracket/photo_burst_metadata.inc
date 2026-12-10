/*
 * AC204: build the three metadata objects for the M timed burst.
 * No camera is opened here. The guarded GStreamer capture dispatch can borrow
 * the resulting array only for the duration of the stock call, which copies
 * its members before submitting the QMMF request.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { SHOTS = 3, ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION = 0x10001,
       ANDROID_SENSOR_EXPOSURE_TIME = 0xe0000 };

struct metadata_ops {
    void (*copy)(void *, const void *);
    void (*destroy)(void *);
    int (*update_i32)(void *, uint32_t, const int32_t *, size_t);
    int (*update_i64)(void *, uint32_t, const int64_t *, size_t);
};

struct metadata {
    _Alignas(8) unsigned char storage[16];
};

struct metadata_array {
    void **pdata;
    unsigned len;
};
_Static_assert(offsetof(struct metadata_array, len) == 8, "64-bit GPtrArray ABI");

struct aeb_request {
    struct metadata frames[SHOTS];
    void *items[SHOTS];
    struct metadata_array array;
};

struct exposure_plan {
    bool manual;
    /* AE compensation units on this AC204 timed-burst route. Six units
     * measured one stop in RAW at the factory neutral AE setting. */
    int32_t compensation;
    int32_t ev_min, ev_max;
    int64_t shutter_ns, shutter_min_ns, shutter_max_ns;
};

static void free_aeb(const struct metadata_ops *ops, struct aeb_request *request)
{
    while (request->array.len) {
        unsigned slot = --request->array.len;
        ops->destroy(&request->frames[slot]);
        request->items[slot] = NULL;
    }
    request->array.pdata = NULL;
}

static int build_aeb(const struct metadata_ops *ops, const void *base,
                     struct exposure_plan plan, struct aeb_request *request)
{
    if (!ops || !ops->copy || !ops->destroy || !base || !request)
        return -1;
    if (plan.manual) {
        if (!ops->update_i64 || plan.shutter_min_ns <= 0 ||
            plan.shutter_ns / 2 < plan.shutter_min_ns ||
            plan.shutter_ns > plan.shutter_max_ns / 2)
            return -1;
    } else {
        if (!ops->update_i32 || (int64_t)plan.compensation - 6 < plan.ev_min ||
            (int64_t)plan.compensation + 6 > plan.ev_max)
            return -1;
    }

    memset(request, 0, sizeof(*request));
    request->array.pdata = request->items;
    for (unsigned i = 0; i < SHOTS; ++i) {
        struct metadata *target = &request->frames[i];
        ops->copy(target, base);
        request->items[i] = target;
        ++request->array.len;
        int status;
        if (plan.manual) {
            int64_t shutter = i == 0 ? plan.shutter_ns / 2 :
                              i == 1 ? plan.shutter_ns : plan.shutter_ns * 2;
            status = ops->update_i64(target, ANDROID_SENSOR_EXPOSURE_TIME, &shutter, 1);
        } else {
            int32_t compensation = plan.compensation + ((int)i - 1) * 6;
            status = ops->update_i32(target, ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, &compensation, 1);
        }
        if (status) {
            free_aeb(ops, request);
            return -1;
        }
    }
    return 0;
}
