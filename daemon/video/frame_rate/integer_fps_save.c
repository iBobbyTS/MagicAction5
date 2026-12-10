#define _GNU_SOURCE

#include <dlfcn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "integer_fps_rates.h"

/* The camera settings save path prints a native cJSON tree before writing it. */
struct json {
    struct json *next, *previous, *child;
    int type;
    char *value;
};

typedef struct json *(*GetItem)(const struct json *, const char *);

static struct json *find_node(GetItem get, const struct json *parent, const char *id)
{
    const struct json *nodes = parent ? get(parent, "nodes") : NULL;
    for (struct json *node = nodes ? nodes->child : NULL; node; node = node->next) {
        struct json *key = get(node, "node_key");
        if (key && key->value && !strncmp(key->value, id, 2) && key->value[2] == ';')
            return node;
    }
    return NULL;
}

static int hex_digit(char value)
{
    if (value >= '0' && value <= '9')
        return value - '0';
    if (value >= 'a' && value <= 'f')
        return value - 'a' + 10;
    return -1;
}

static int decode_byte(const char *text)
{
    int high = hex_digit(text[0]), low = hex_digit(text[1]);
    return high < 0 || low < 0 ? -1 : 16 * high + low;
}

static bool integer_format(const char *value, size_t length, int mode)
{
    if (length != 52 || memcmp(value + 10, "e8030000", 8))
        return false;
    uint32_t numerator = 0;
    for (unsigned i = 0; i < 4; i++) {
        int high = hex_digit(value[2 + 2 * i]), low = hex_digit(value[3 + 2 * i]);
        if (high < 0 || low < 0)
            return false;
        numerator |= (uint32_t)(16 * high + low) << (8 * i);
    }
    return numerator % 1000 == 0 && ml_fps_mode_format(mode, decode_byte(value), numerator / 1000);
}

static void remove_alias_keys(char *key, int mode)
{
    char *write = key;
    const char *read = key;
    while (*read) {
        const char *delimiter = strpbrk(read, ",;");
        if (!delimiter)
            return;
        size_t length = (size_t)(delimiter - read);
        if (!integer_format(read, length, mode)) {
            if (write != key)
                *write++ = ',';
            memmove(write, read, length);
            write += length;
        }
        if (*delimiter == ';') {
            memmove(write, delimiter, strlen(delimiter) + 1);
            return;
        }
        read = delimiter + 1;
    }
}

static bool integer_capability(const char *item, int mode)
{
    switch (decode_byte(item + 2)) {
#define ML_FPS_ENUM(hz, full, stock, fraction, exact, sensor, selector) \
    case exact: return ml_fps_mode_format(mode, decode_byte(item), hz);
        ML_FPS_RATES(ML_FPS_ENUM)
#undef ML_FPS_ENUM
    default:
        return false;
    }
}

static void hex_byte(char *where, unsigned byte)
{
    static const char digits[] = "0123456789abcdef";
    where[0] = digits[(byte >> 4) & 15];
    where[1] = digits[byte & 15];
}

static void remove_capabilities(char *cap, int mode)
{
    if (!cap || strlen(cap) < 14 || strncmp(cap, "02000001", 8) != 0)
        return;
    int upper = hex_digit(cap[12]), lower = hex_digit(cap[13]);
    if (upper < 0 || lower < 0)
        return;
    unsigned count = (unsigned)(16 * upper + lower);
    if (strlen(cap) != 14 + 6 * count)
        return;
    unsigned kept = 0;
    for (unsigned i = 0; i < count; i++) {
        char *item = cap + 14 + 6 * i;
        if (!integer_capability(item, mode)) {
            memmove(cap + 14 + 6 * kept, item, 6);
            kept++;
        }
    }
    if (kept != count) {
        unsigned length = 1 + 3 * kept;
        hex_byte(cap + 8, length);
        hex_byte(cap + 10, length >> 8);
        hex_byte(cap + 12, kept);
        cap[14 + 6 * kept] = '\0';
    }
}

static void keep_factory_video_settings(GetItem get, struct json *root, const char *id)
{
    int mode = decode_byte(id);
    struct json *video = find_node(get, get(root, "topmode"), id);
    struct json *default_slot = video ? find_node(get, get(video, "custom_id"), "00") : NULL;
    struct json *cam = default_slot ? find_node(get, get(default_slot, "camdev"), "00") : NULL;
    struct json *format = cam ? get(cam, "v_format") : NULL;
    if (!format)
        return;

    struct json *current = get(format, "cur_node");
    char *selected = current ? current->value : NULL;
    if (selected && integer_format(selected, strcspn(selected, ";"), mode)) {
        memcpy(selected + 10, "e9030000", 8);
        if ((!memcmp(selected + 36, selected + 2, 8) ||
             (mode == ML_FPS_SLOW && !memcmp(selected + 36, "30750000", 8))) &&
            !memcmp(selected + 44, "e8030000", 8))
            memcpy(selected + 44, "e9030000", 8);
    }
    struct json *nodes = get(format, "nodes");
    for (struct json *node = nodes ? nodes->child : NULL; node; node = node->next) {
        struct json *key = get(node, "node_key");
        if (key && key->value)
            remove_alias_keys(key->value, mode);
    }
    struct json *capability = get(cam, "camcap_video_format");
    if (capability)
        remove_capabilities(capability->value, mode);
}

__attribute__((visibility("default")))
char *usf_json_print(const struct json *root)
{
    char *(*original)(const struct json *) = dlsym(RTLD_NEXT, "usf_json_print");
    if (!original)
        return NULL;
    const void *address = __builtin_extract_return_addr(__builtin_return_address(0));
    Dl_info caller = {0};
    if (!root || !dladdr(address, &caller) || !caller.dli_fname ||
        strcmp(caller.dli_fname, "/usr/lib/libdcam_usm_v2.so") != 0 ||
        (uintptr_t)address - (uintptr_t)caller.dli_fbase != 0xd6f8)
        return original(root);
    GetItem get = dlsym(RTLD_DEFAULT, "cJSON_GetObjectItem");
    struct json *(*duplicate)(const struct json *, int) = dlsym(RTLD_DEFAULT, "cJSON_Duplicate");
    void (*discard)(struct json *) = dlsym(RTLD_DEFAULT, "cJSON_Delete");
    if (!get || !duplicate || !discard)
        return original(root);
    struct json *version = get(root, "md5sum");
    if (!version || !version->value || strcmp(version->value, "8fa3da1bd5824508d2568c34a649eeb3"))
        return original(root);
    struct json *clone = duplicate(root, 1);
    if (!clone)
        return original(root);
    static const char *const modes[] = {"01", "28", "34", "00", "02", "0a"};
    for (unsigned i = 0; i < sizeof(modes) / sizeof(*modes); ++i)
        keep_factory_video_settings(get, clone, modes[i]);
    char *result = original(clone);
    discard(clone);
    return result;
}

/* The stock timecode recovery file must also remain readable before application overlays load. */
__attribute__((visibility("default")))
int timecode_recovery_info_save(const uint8_t *info)
{
    int (*original)(const uint8_t *) = dlsym(RTLD_NEXT, "timecode_recovery_info_save");
    if (!original)
        return 1001;
    const void *address = __builtin_extract_return_addr(__builtin_return_address(0));
    Dl_info caller = {0};
    if (!info || !dladdr(address, &caller) || !caller.dli_fname ||
        strcmp(caller.dli_fname, "/usr/lib/libtimecode.so") != 0 ||
        (uintptr_t)address - (uintptr_t)caller.dli_fbase != 0x2aea4)
        return original(info);

    uint32_t numerator, denominator;
    memcpy(&numerator, info + 3, sizeof(numerator));
    memcpy(&denominator, info + 7, sizeof(denominator));
    if (denominator != 1000 || numerator % 1000 != 0 || !ml_integer_fps(numerator / 1000))
        return original(info);
    uint8_t compatible[179];
    memcpy(compatible, info, sizeof(compatible));
    denominator = 1001;
    memcpy(compatible + 7, &denominator, sizeof(denominator));
    return original(compatible);
}
