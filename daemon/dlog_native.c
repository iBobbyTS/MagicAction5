/* The AC204 CamX build is hash-checked by dlog-runtime.sh. Only the main
 * ordinary D-Log M recording pass receives new ISP parameters. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define RUNTIME "/run/magiclapse-dlog/"
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

typedef int (*gamma_execute_fn)(void *, void *);
typedef bool (*gamma_setting_fn)(const void *, const float *, const void *, void *);
typedef int (*cc_commands_fn)(void *, void *, void *);
typedef void *(*copy_fn)(void *, const void *, size_t);

static const char camx_path[] = "/usr/lib/hw/camera.qcom.so";
static const char recording_pass[] = "DjiCommonOfflineEISVideo_IPE1_cam0_MainPass_Default_Ins0";

static gamma_execute_fn original_gamma_execute;
static gamma_setting_fn original_gamma_setting;
static cc_commands_fn original_cc_commands;
static copy_fn original_copy;
static uintptr_t cached_gamma_return;
static _Thread_local bool main_gamma;
static _Atomic bool gamma_seen, cc_seen, gamma_applied, cc_applied;
static float gamma_curve[3][257];
static uint32_t gamma_words[3][256];

/* Row-major correction in the native stage's channel order. */
static const float correction[3][3] = {
    {.9069783965f, -.0007408585f, .0937624620f},
    {.0557022316f, .7767061057f, .1675916626f},
    {-.0009384913f, .0058087433f, .9951297481f},
};

static void *pointer_at(const void *object, size_t offset)
{
    void *pointer;
    memcpy(&pointer, (const char *)object + offset, sizeof(pointer));
    return pointer;
}

static bool is_recording_pass(const void *object, size_t label_offset, const void *input)
{
    const char *label = pointer_at(object, label_offset);
    if (!input || !label || strcmp(label, recording_pass))
        return false;
    const uint32_t *mode = pointer_at(input, 0x1f58);
    static const uint32_t dlogm_uhd[] = {7, 0, 0, 1, 12, 2, 2, 3, 13, 4, 0, 5, 0, 6, 0};
    return mode && !memcmp(mode, dlogm_uhd, sizeof(dlogm_uhd));
}

static void log_once(_Atomic bool *seen, const char *message)
{
    if (!atomic_exchange(seen, true))
        fprintf(stderr, "magiclapse-dlog: %s\n", message);
}

static int gamma_execute(void *object, void *input)
{
    bool previous = main_gamma;
    main_gamma = is_recording_pass(object, 0xc0, input);
    if (main_gamma)
        log_once(&gamma_seen, "stock main recording Gamma151 reached");
    int result = original_gamma_execute(object, input);
    main_gamma = previous;
    return result;
}

static bool gamma_setting(const void *input, const float *region, const void *enable, void *output)
{
    if (main_gamma && region && output && access(RUNTIME "armed", R_OK) == 0) {
        bool result = original_gamma_setting(input, gamma_curve[0], enable, output);
        if (result)
            log_once(&gamma_applied, "calibrated Gamma151 programmed");
        return result;
    }
    return original_gamma_setting(input, region, enable, output);
}

/* The main pass can load an already packed stock curve from its cache. Keep
 * the stock allocation and commit, substituting the source at this call only. */
static void *gamma_cache_copy(void *destination, const void *source, size_t size)
{
    if (main_gamma && size == sizeof(gamma_words) &&
        (uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0)) == cached_gamma_return &&
        access(RUNTIME "armed", R_OK) == 0) {
        source = gamma_words;
        log_once(&gamma_applied, "calibrated Gamma151 cache substituted");
    }
    return original_copy(destination, source, size);
}

/* The 780 has two banks with one signed 12-bit coefficient per field.
 * Adjust each native matrix while retaining its own gain and other controls. */
static const uint8_t cc_word[] = {5, 1, 3, 4, 0, 2, 4, 0, 2};

static bool correct_cc_bank(uint32_t *bank, unsigned int q)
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
    if (!is_recording_pass(object, 0x8, input))
        return original_cc_commands(object, input, offsets);
    log_once(&cc_seen, "stock main recording IPECC141 reached");
    if (access(RUNTIME "armed", R_OK) != 0)
        return original_cc_commands(object, input, offsets);
    const uint32_t *stock = pointer_at(object, 0x30);
    uint32_t registers[21];
    if (!stock)
        return original_cc_commands(object, input, offsets);
    memcpy(registers, stock, sizeof(registers));
    /* Both Q selectors live in word 10. Word 20 is the second bank enable.
     * The stock packer leaves unused and reserved register bits untouched. */
    unsigned int first_q = 7 + (registers[10] & 3u);
    unsigned int second_q = 7 + ((registers[10] >> 5) & 3u);
    if (!correct_cc_bank(registers + 1, first_q) ||
        ((registers[20] & 1) && !correct_cc_bank(registers + 11, second_q)))
        return original_cc_commands(object, input, offsets);

    /* CreateCmdList only reads these object fields and copies registers into
     * the original command buffer. Keep the vendor object and cache intact. */
    uintptr_t shadow[7];
    memcpy(shadow, object, sizeof(shadow));
    shadow[6] = (uintptr_t)registers;
    int result = original_cc_commands(shadow, input, offsets);
    if (!result)
        log_once(&cc_applied, "calibrated IPECC141 programmed");
    return result;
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
    original_gamma_execute = (gamma_execute_fn)*execute_slot;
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
    if (!base || !install_callbacks(base)) {
        fputs("magiclapse-dlog: native CamX callbacks unavailable\n", stderr);
        return NULL;
    }
    int fd = open(RUNTIME "ready", O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_CLOEXEC, 0600);
    if (fd >= 0) {
        if (dprintf(fd, "%ld\n", (long)getpid()) <= 0)
            unlink(RUNTIME "ready");
        close(fd);
    }
    return NULL;
}

static void __attribute__((constructor)) init_dlog(void)
{
    static const char qmmf[] = "/usr/bin/qmmf-server";
    char executable[128];
    ssize_t size = readlink("/proc/self/exe", executable, sizeof(executable));
    if (size != sizeof(qmmf) - 1 || memcmp(executable, qmmf, sizeof(qmmf) - 1))
        return;
    for (size_t i = 0; i < ARRAY_LEN(gamma_curve[0]); ++i) {
        float linear = 1.6271431872f * (float)i / 256.f;
        float log_code = linear <= .0078f ? .0929f + 6.025f * linear :
            .584555f + .256663f * log10f(.0108f + .9892f * linear);
        gamma_curve[0][i] = gamma_curve[1][i] = gamma_curve[2][i] = roundf(1023.f * log_code);
    }
    for (size_t i = 0; i < ARRAY_LEN(gamma_words[0]); ++i) {
        uint32_t knot = (uint32_t)gamma_curve[0][i];
        uint32_t delta = (uint32_t)gamma_curve[0][i + 1] - knot;
        gamma_words[0][i] = gamma_words[1][i] = gamma_words[2][i] = knot | (delta << 10);
    }
    pthread_t thread;
    if (!pthread_create(&thread, NULL, wait_for_camx, NULL))
        pthread_detach(thread);
}
