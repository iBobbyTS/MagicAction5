/* The AC204 CamX build is hash-checked by video-log-runtime.sh. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <unistd.h>

#include "video_color_state.h"

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
/* Archived experiment. Keep disabled in normal builds. See docs/findings/log-highlights.md. */
#define ML_EXPERIMENTAL_LOG_HIGHLIGHTS 0

typedef int (*iq_execute_fn)(void *, void *);
typedef bool (*gamma_setting_fn)(const void *, const float *, const void *, void *);
typedef int (*cc_commands_fn)(void *, void *, void *);
typedef void *(*copy_fn)(void *, const void *, size_t);

static const char camx_path[] = "/usr/lib/hw/camera.qcom.so";
static const char recording_pass[] = "DjiCommonOfflineEISVideo_IPE1_cam0_MainPass_Default_Ins0";
static const char *const preview_pass[] = {
    "DjiLowpowerPreview_IPE0_cam0_MainPass_Default_Ins0",
    "DjiCommonRealtimeEISPreview_IPE0_cam0_MainPass_Default_Ins0",
};

static iq_execute_fn original_gamma_execute;
static gamma_setting_fn original_gamma_setting;
static cc_commands_fn original_cc_commands;
static copy_fn original_copy;
static uintptr_t cached_gamma_return;
static _Atomic int preview_color;
static _Atomic int preview_applied[ARRAY_LEN(preview_pass)];
static _Atomic int preview_cc_applied[ARRAY_LEN(preview_pass)];
static _Atomic bool gamma_seen, cc_seen;
struct gamma_table {
    float curve[3][257];
    uint32_t packed[3][256];
    _Atomic bool applied;
};
static _Thread_local struct gamma_table *gamma_override;
static _Thread_local bool gamma_programmed;
static struct {
    struct gamma_table log, sdr;
    _Atomic bool cc_applied;
    const float correction[3][3];
} tuning[] = {
    [ML_COLOR_DLOG - 1] = {.correction = {
        {.9069783965f, -.0007408585f, .0937624620f},
        {.0557022316f, .7767061057f, .1675916626f},
        {-.0009384913f, .0058087433f, .9951297481f},
    }},
    /* Post-Gamma correction fitted to the R6 III 5600 K chart.
       Composition with the active stock matrix retains its WB tuning. */
    [ML_COLOR_CLOG2 - 1] = {.correction = {
        {.7326289542f, .0699950745f, .1973759712f},
        {.1028555478f, .6888021868f, .2083422654f},
        {.0458199768f, .1349285283f, .8192514950f},
    }},
};

static void *pointer_at(const void *object, size_t offset)
{
    void *pointer;
    memcpy(&pointer, (const char *)object + offset, sizeof(pointer));
    return pointer;
}

/* Both scene variants occur on AC204 with the same Gamma151 chromatix.
 * Do not relax the pass label, use case, feature or sensor selector. */
static bool matches_selector(const uint32_t *mode, const uint32_t expected[15])
{
    return mode && (mode[12] == 0 || mode[12] == 22) &&
           !memcmp(mode, expected, 12 * sizeof(*mode)) &&
           mode[13] == expected[13] && mode[14] == expected[14];
}

static _Atomic uint64_t *applied;

static void publish_color(unsigned channel, int color)
{
    if (applied)
        atomic_store(&applied[channel], color ? (ml_color_clock_ms() << 8) | (unsigned)color : 0);
}

static bool is_recording_pass(const void *object, size_t label_offset, const void *input)
{
    const char *label = pointer_at(object, label_offset);
    if (!input || !label || strcmp(label, recording_pass))
        return false;
    const uint32_t *mode = pointer_at(input, 0x1f58);
    static const uint32_t dlogm_uhd[] = {7, 0, 0, 1, 12, 2, 2, 3, 13, 4, 0, 5, 0, 6, 0};
    return matches_selector(mode, dlogm_uhd);
}

static int viewfinder_pass(const void *object, size_t label_offset, const void *input)
{
    const char *label = pointer_at(object, label_offset);
    if (!input || !label)
        return -1;
    const uint32_t *mode = pointer_at(input, 0x1f58);
    static const uint32_t selectors[][15] = {
        {7, 0, 0, 1, 19, 2, 0, 3, 12, 4, 0, 5, 0, 6, 0},
        {7, 0, 0, 1, 12, 2, 0, 3, 12, 4, 0, 5, 0, 6, 0},
    };
    for (size_t i = 0; mode && i < ARRAY_LEN(preview_pass); ++i)
        if (!strcmp(label, preview_pass[i]) && matches_selector(mode, selectors[i]))
            return (int)i;
    return -1;
}

static void log_once(_Atomic bool *seen, const char *message)
{
    if (!atomic_exchange(seen, true))
        fprintf(stderr, "magicaction5-video-log: %s\n", message);
}

#if ML_EXPERIMENTAL_LOG_HIGHLIGHTS
#include "log_highlight_experiment.inc"
#endif

static struct gamma_table *profile_gamma(int color, bool restore, bool realtime_ife)
{
#if ML_EXPERIMENTAL_LOG_HIGHLIGHTS
    if (realtime_ife)
        return restore ? &highlight_gamma[color - 1].sdr : &highlight_gamma[color - 1].log;
#else
    (void)realtime_ife;
#endif
    return restore ? &tuning[color - 1].sdr : &tuning[color - 1].log;
}

static int gamma_execute(void *object, void *input)
{
    struct gamma_table *previous = gamma_override;
    bool previous_programmed = gamma_programmed;
    gamma_override = NULL;
    gamma_programmed = false;
    int view = -1, mode = 0;
    void *previous_chromatix = NULL;
    bool recording = is_recording_pass(object, 0xc0, input);
    int color = ML_COLOR_STOCK;
    if (recording) {
        log_once(&gamma_seen, "stock main recording Gamma151 reached");
        color = ml_active_video_color();
        if (color)
            gamma_override = profile_gamma(color, false, true);
    } else if ((view = viewfinder_pass(object, 0xc0, input)) >= 0) {
        mode = atomic_load_explicit(&preview_color, memory_order_relaxed);
        if (mode > 0)
            gamma_override = profile_gamma((mode + 1) / 2, mode % 2 == 0, view == 1);
        if (mode != atomic_load(&preview_applied[view]) && pointer_at(object, 0xe48)) {
            /* CheckDependenceChange compares these two Chromatix pointers.
               Invalidate the cached choice once so the vendor rebuilds its DMI
               buffer at the usual request boundary, including on return to stock. */
            previous_chromatix = pointer_at(object, 0x198);
            if (previous_chromatix)
                memset((char *)object + 0x198, 0, sizeof(previous_chromatix));
        }
    }
    int result = original_gamma_execute(object, input);
    if (recording && (!color || (!result && gamma_programmed)))
        publish_color(0, color);
    if (view >= 0) {
        if (previous_chromatix && !pointer_at(object, 0x198))
            memcpy((char *)object + 0x198, &previous_chromatix, sizeof(previous_chromatix));
        if (!result && gamma_programmed && atomic_exchange(&preview_applied[view], mode) != mode)
            fprintf(stderr, "magicaction5-video-log: viewfinder %d gamma mode %d\n", view, mode);
    }
    gamma_override = previous;
    gamma_programmed = previous_programmed;
    return result;
}

static bool gamma_setting(const void *input, const float *region, const void *enable, void *output)
{
    if (gamma_override && region && output)
        region = gamma_override->curve[0];
    bool result = original_gamma_setting(input, region, enable, output);
    if (result) {
        gamma_programmed = true;
        if (gamma_override)
            log_once(&gamma_override->applied, "custom Gamma151 programmed");
    }
    return result;
}

/* The main pass can load an already packed stock curve from its cache. Keep
 * the stock allocation and commit, substituting the source at this call only. */
static void *gamma_cache_copy(void *destination, const void *source, size_t size)
{
    if (size == sizeof(tuning[0].log.packed) &&
        (uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0)) == cached_gamma_return) {
        gamma_programmed = true;
        if (gamma_override) {
            source = gamma_override->packed;
            log_once(&gamma_override->applied, "custom Gamma151 cache substituted");
        }
    }
    return original_copy(destination, source, size);
}

/* The 780 has two banks with one signed 12-bit coefficient per field.
 * Adjust each native matrix while retaining its own gain and other controls. */
static const uint8_t cc_word[] = {5, 1, 3, 4, 0, 2, 4, 0, 2};

static bool correct_cc_bank(uint32_t *bank, unsigned int q, const float correction[3][3])
{
    float original[3][3], fresh[3][3];
    if ((bank[6] >> 19) || (bank[7] >> 19) || (bank[8] >> 19))
        return false;
    for (size_t i = 0; i < 9; ++i) {
        unsigned int shift = i >= 6 ? 16 : 0;
        int field = (bank[cc_word[i]] >> shift) & 0xfff;
        original[i/3][i%3] = (field - ((field & 0x800) << 1)) / (float)(1u << q);
    }
    for (size_t row = 0; row < 3; ++row) {
        for (size_t col = 0; col < 3; ++col) {
            fresh[row][col] = correction[row][0] * original[0][col] +
                              correction[row][1] * original[1][col] +
                              correction[row][2] * original[2][col];
        }
    }
    for (size_t i = 0; i < 9; ++i) {
        long field = lroundf(fresh[i/3][i%3] * (float)(1u << q));
        if (field < -2048 || field > 2047)
            return false;
        unsigned int shift = i >= 6 ? 16 : 0;
        uint32_t *word = &bank[cc_word[i]];
        *word = (*word & ~(0xfffu << shift)) | (((uint32_t)field & 0xfffu) << shift);
    }
    return true;
}

static int cc_commands(void *object, void *input, void *offsets)
{
    bool recording = is_recording_pass(object, 0x8, input);
    int color = ML_COLOR_STOCK;
    int view = -1;
    if (recording) {
        log_once(&cc_seen, "stock main recording IPECC141 reached");
        color = ml_active_video_color();
    } else {
        int mode = atomic_load_explicit(&preview_color, memory_order_relaxed);
        if (mode % 2) {
            view = viewfinder_pass(object, 0x8, input);
            if (view >= 0)
                color = (mode + 1) / 2;
        }
    }
    if (!color) {
        if (recording)
            publish_color(1, ML_COLOR_STOCK);
        return original_cc_commands(object, input, offsets);
    }
    const uint32_t *stock = pointer_at(object, 0x30);
    uint32_t registers[21];
    if (!stock)
        return original_cc_commands(object, input, offsets);
    memcpy(registers, stock, sizeof(registers));
    /* Both Q selectors live in word 10. Word 20 is the second bank enable.
     * The stock packer leaves unused and reserved register bits untouched. */
    unsigned int first_q = 7 + (registers[10] & 3u);
    unsigned int second_q = 7 + ((registers[10] >> 5) & 3u);
    const float (*correction)[3] = tuning[color - 1].correction;
    if (!correct_cc_bank(registers + 1, first_q, correction) ||
        ((registers[20] & 1) && !correct_cc_bank(registers + 11, second_q, correction)))
        return original_cc_commands(object, input, offsets);

    /* CreateCmdList only reads these object fields and copies registers into
     * the original command buffer. Keep the vendor object and cache intact. */
    uintptr_t shadow[7];
    memcpy(shadow, object, sizeof(shadow));
    shadow[6] = (uintptr_t)registers;
    int result = original_cc_commands(shadow, input, offsets);
    if (!result && recording) {
        publish_color(1, color);
        log_once(&tuning[color - 1].cc_applied, color == ML_COLOR_CLOG2 ?
                 "C-Log2 IPECC141 programmed" : "calibrated IPECC141 programmed");
    }
    if (!result && view >= 0 && atomic_load(&preview_cc_applied[view]) != color) {
        atomic_store(&preview_cc_applied[view], color);
        fprintf(stderr, "magicaction5-video-log: viewfinder %d color matrix profile %d\n", view, color);
    }
    return result;
}

static int read_preview_request(const char *path, bool *restoring)
{
    *restoring = false;
    char text[32];
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return ML_PREVIEW_STOCK;
    ssize_t len = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (len <= 0)
        return ML_PREVIEW_STOCK;
    text[len] = '\0';
    int pid, mode, lut = 0;
    if (sscanf(text, "%d %d %d", &pid, &mode, &lut) < 2 || pid <= 1 ||
        (mode != ML_PREVIEW_FLAT && mode != ML_PREVIEW_SDR) || kill(pid, 0))
        return ML_PREVIEW_STOCK;
    *restoring = lut >= 1 && lut <= 3;
    return mode;
}

static void watch_preview_state(void)
{
    int fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (fd < 0)
        return;
    if (inotify_add_watch(fd, ML_LOG_RUNTIME, IN_MOVED_TO | IN_CLOSE_WRITE | IN_DELETE) < 0)
        goto done;
    int ready = open(ML_PREVIEW_READY, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (ready < 0)
        goto done;
    /* An empty marker still means legacy per-profile input. */
    bool capable = write(ready, "clog2\n", 6) == 6;
    close(ready);
    struct pollfd changes = {fd, POLLIN, 0};
    for (;;) {
        bool rear_lut, front_lut;
        int rear = read_preview_request(ML_PREVIEW_REAR, &rear_lut);
        int front = read_preview_request(ML_PREVIEW_FRONT, &front_lut);
        int color = rear && front ? ml_active_video_color() : ML_COLOR_STOCK;
        bool common = capable && rear_lut && front_lut && !access(ML_PREVIEW_COMMON, F_OK);
        atomic_store(&preview_color, ml_preview_tuning(color, rear, front, common));
        int event = poll(&changes, 1, 1000);
        if (event < 0 && errno != EINTR)
            break;
        if (event > 0) {
            char events[1024];
            if (read(fd, events, sizeof(events)) < 0 && errno != EAGAIN && errno != EINTR)
                break;
        }
    }
    atomic_store(&preview_color, 0);
    unlink(ML_PREVIEW_READY);
done:
    close(fd);
}

static int find_camx(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    if (strcmp(info->dlpi_name, camx_path))
        return 0;
    *(uintptr_t *)data = info->dlpi_addr;
    return 1;
}

static bool install_callbacks(uintptr_t base)
{
    enum {
        GAMMA_EXECUTE_SLOT = 0x1e220f0, GAMMA_EXECUTE = 0xefd0e0,
        GAMMA_SETTING_SLOT = 0x1e5c2c0, GAMMA_SETTING = 0x1312dd0,
        CC_COMMANDS_SLOT = 0x1e4b6e8, CC_COMMANDS = 0x124f7f0,
        CAMX_COPY_SLOT = 0x1e5a5f0, CACHED_GAMMA_RETURN = 0xefcbec,
    };
    uintptr_t *execute_slot = (uintptr_t *)(base + GAMMA_EXECUTE_SLOT);
    uintptr_t *setting_slot = (uintptr_t *)(base + GAMMA_SETTING_SLOT);
    uintptr_t *cc_slot = (uintptr_t *)(base + CC_COMMANDS_SLOT);
    uintptr_t *copy_slot = (uintptr_t *)(base + CAMX_COPY_SLOT);
    uintptr_t libc_copy = (uintptr_t)dlsym(RTLD_DEFAULT, "memcpy");
    if (*execute_slot != base + GAMMA_EXECUTE || *setting_slot != base + GAMMA_SETTING ||
        *cc_slot != base + CC_COMMANDS || !libc_copy || *copy_slot != libc_copy ||
        sysconf(_SC_PAGESIZE) != 4096)
        return false;
    void *execute_page = (void *)((uintptr_t)execute_slot & ~(uintptr_t)4095);
    void *cc_page = (void *)((uintptr_t)cc_slot & ~(uintptr_t)4095);
    if (mprotect(execute_page, 4096, PROT_READ | PROT_WRITE))
        return false;
    if (mprotect(cc_page, 4096, PROT_READ | PROT_WRITE)) {
        mprotect(execute_page, 4096, PROT_READ);
        return false;
    }
    original_gamma_execute = (iq_execute_fn)*execute_slot;
    original_gamma_setting = (gamma_setting_fn)*setting_slot;
    original_cc_commands = (cc_commands_fn)*cc_slot;
    original_copy = (copy_fn)libc_copy;
    cached_gamma_return = base + CACHED_GAMMA_RETURN;
    __atomic_store_n(copy_slot, (uintptr_t)gamma_cache_copy, __ATOMIC_RELEASE);
    __atomic_store_n(setting_slot, (uintptr_t)gamma_setting, __ATOMIC_RELEASE);
    __atomic_store_n(execute_slot, (uintptr_t)gamma_execute, __ATOMIC_RELEASE);
    __atomic_store_n(cc_slot, (uintptr_t)cc_commands, __ATOMIC_RELEASE);
    int execute_result = mprotect(execute_page, 4096, PROT_READ);
    int cc_result = mprotect(cc_page, 4096, PROT_READ);
    return execute_result == 0 && cc_result == 0;
}

static void *wait_for_camx(void *unused)
{
    (void)unused;
    uintptr_t base = 0;
    for (unsigned int i = 0; i < 150 && !base; ++i) {
        dl_iterate_phdr(find_camx, &base);
        if (!base)
            usleep(100000);
    }
    int state = open(ML_LOG_APPLIED, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (state >= 0) {
        if (!ftruncate(state, 16)) {
            void *mapping = mmap(NULL, 16, PROT_READ | PROT_WRITE, MAP_SHARED, state, 0);
            if (mapping != MAP_FAILED) {
                applied = mapping;
                publish_color(0, 0);
                publish_color(1, 0);
            }
        }
        close(state);
    }
    if (!base || !install_callbacks(base)) {
        fputs("magicaction5-video-log: native CamX callbacks unavailable\n", stderr);
        return NULL;
    }
#if ML_EXPERIMENTAL_LOG_HIGHLIGHTS
    if (!install_highlight_experiment(base)) {
        fputs("magicaction5-video-log: experimental highlight callbacks unavailable\n", stderr);
        return NULL;
    }
#endif
    int fd = open(ML_CLOG2_READY, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0)
        close(fd);
    fd = open(ML_LOG_RUNTIME "ready", O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_CLOEXEC, 0600);
    if (fd >= 0) {
        if (dprintf(fd, "%ld\n", (long)getpid()) <= 0)
            unlink(ML_LOG_RUNTIME "ready");
        close(fd);
    }
    watch_preview_state();
    return NULL;
}

static float dlog_encode(float linear)
{
    return linear <= .0078f ? .0929f + 6.025f * linear :
           .584555f + .256663f * log10f(.0108f + .9892f * linear);
}

/* Match the measured Pocket 4P mid/high neutral response with a smooth
   correction that reaches eight video-range codes and leaves both ends intact. */
static float dlog_calibrated_encode(float linear)
{
    float code = dlog_encode(linear);
    float position = (876.f * code + 64.f - 460.f) / 340.f;
    if (position <= 0.f || position >= 1.f)
        return code;
    float weight = 4.f * position * (1.f - position);
    return code - (8.f / 876.f) * weight * weight;
}

/* Match the neutral saturation plateau in the Pocket 4P D-Log reference. */
static const float dlog_linear_clip = 10.2f;

/* Canon Log Gamma Curves, Appendix A. Gamma151 accepts nonnegative input.
   Canon's scene-linear 1.0 corresponds to 90% reflectance. */
static float clog2_encode(float linear)
{
    return .092864125f + .24136077f * log10f(1.f + 87.099375f * linear);
}

/* Map the end of the stock ISP input range to the R6 III 1600% point. */
static const float clog2_linear_clip = 16.f;

/* Direct SDR view from the same scene exposure. The Canon equation uses 90%
   reflectance for its reference white, while D-Log uses unit scene exposure.
   The shoulder keeps preview highlights within the SDR output. */
static float sdr_encode(float linear, float shoulder, float peak)
{
    float value = linear;
    if (linear > shoulder) {
        /* Match the slope at the knee and reserve display white for the
           end of the calibrated Log range. */
        float highlight = linear - shoulder;
        float compression = 1.f / (1.f - shoulder) - 1.f / (peak - shoulder);
        value = shoulder + highlight / (1.f + highlight * compression);
    }
    return value < .018f ? 4.5f * value : 1.099f * powf(value, .45f) - .099f;
}

/* Approximate the original neutral SDR output through the native D-Log M
 * display assist. Fit the inverse on the measured video-plane and panel LUTs
 * for both AC204 outputs. Fold it into the ISP Gamma table at start-up. */
static float assist_input(float sdr)
{
    static const float code[33] = {
        0.f, .078956f, .100984f, .147137f, .176256f, .209341f, .237814f,
        .266303f, .292042f, .318739f, .343275f, .368329f, .393743f,
        .418878f, .444644f, .472397f, .499649f, .526018f, .552296f,
        .577699f, .602946f, .628553f, .655752f, .682280f, .708952f,
        .733528f, .759827f, .786224f, .811741f, .843401f, .870845f,
        .912295f, .973736f,
    };
    float position = sdr * (ARRAY_LEN(code) - 1);
    unsigned int index = (unsigned int)position;
    if (index >= ARRAY_LEN(code) - 1)
        return code[ARRAY_LEN(code) - 1];
    return code[index] + (code[index + 1] - code[index]) * (position - (float)index);
}

static float dlog_restore(float linear)
{
    return assist_input(sdr_encode(linear, .50f, dlog_linear_clip));
}

static float dlog_calibrated_restore(float linear)
{
    float code = dlog_calibrated_encode(linear);
    if (code != dlog_encode(linear))
        linear = (powf(10.f, (code - .584555f) / .256663f) - .0108f) / .9892f;
    return dlog_restore(linear);
}

static float clog2_restore(float linear)
{
    return assist_input(sdr_encode(.90f * linear, .40f, .90f * clog2_linear_clip));
}

static void make_gamma(struct gamma_table *table, float gain, float (*encode)(float))
{
    for (size_t i = 0; i < ARRAY_LEN(table->curve[0]); ++i) {
        float knot = roundf(1023.f * encode(gain * (float)i / 256.f));
        for (size_t channel = 0; channel < 3; ++channel)
            table->curve[channel][i] = knot;
    }
    for (size_t i = 0; i < ARRAY_LEN(table->packed[0]); ++i) {
        uint32_t knot = (uint32_t)table->curve[0][i];
        uint32_t delta = (uint32_t)table->curve[0][i + 1] - knot;
        uint32_t word = knot | (delta << 10);
        for (size_t channel = 0; channel < 3; ++channel)
            table->packed[channel][i] = word;
    }
}

static void __attribute__((constructor)) init_video_log_native(void)
{
    static const char qmmf[] = "/usr/bin/qmmf-server";
    char executable[128];
    ssize_t size = readlink("/proc/self/exe", executable, sizeof(executable));
    if (size != sizeof(qmmf) - 1 || memcmp(executable, qmmf, sizeof(qmmf) - 1))
        return;
    make_gamma(&tuning[ML_COLOR_DLOG - 1].log, dlog_linear_clip, dlog_calibrated_encode);
    make_gamma(&tuning[ML_COLOR_CLOG2 - 1].log, clog2_linear_clip, clog2_encode);
    make_gamma(&tuning[ML_COLOR_DLOG - 1].sdr, dlog_linear_clip, dlog_calibrated_restore);
    make_gamma(&tuning[ML_COLOR_CLOG2 - 1].sdr, clog2_linear_clip, clog2_restore);
#if ML_EXPERIMENTAL_LOG_HIGHLIGHTS
    make_gamma(&highlight_gamma[ML_COLOR_DLOG - 1].log, 16.2f, dlog_encode);
    make_gamma(&highlight_gamma[ML_COLOR_CLOG2 - 1].log, 24.8f, clog2_encode);
    make_gamma(&highlight_gamma[ML_COLOR_DLOG - 1].sdr, 16.2f, dlog_restore);
    make_gamma(&highlight_gamma[ML_COLOR_CLOG2 - 1].sdr, 24.8f, clog2_restore);
#endif
    pthread_t thread;
    if (!pthread_create(&thread, NULL, wait_for_camx, NULL))
        pthread_detach(thread);
}
