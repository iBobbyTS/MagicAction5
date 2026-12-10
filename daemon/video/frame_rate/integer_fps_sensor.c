#define _GNU_SOURCE

#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#include "integer_fps_rates.h"

#define QMMF_CONFIGURE "_ZN4qmmf13cameraadaptor19Camera3DeviceClient22ConfigureStreamsLockedEb"

static bool read_self(const void *source, void *dest, size_t size)
{
    if (!source)
        return false;
    struct iovec local = {dest, size};
    struct iovec source_view = {(void *)source, size};
    return process_vm_readv(getpid(), &local, 1, &source_view, 1, 0) == (ssize_t)size;
}

struct mode_data {
    uint32_t timing[2];
    double fps;
    uint32_t values[4];
    const uint8_t *row;
    uint32_t *settings[4];
};

static bool read_mode(const uint8_t *row, struct mode_data *mode)
{
    unsigned count = 0;
    const uint8_t *registers = NULL;
    mode->row = row;
    if (!read_self(row + 0x6c, mode->timing, sizeof(mode->timing)) ||
        !read_self(row + 0x88, &mode->fps, sizeof(mode->fps)) ||
        !read_self(row + 0xc8, &count, sizeof(count)) || count == 0 || count > 512 ||
        !read_self(row + 0xd0, &registers, sizeof(registers)) || !registers)
        return false;
    for (unsigned index = 0; index < count; index++) {
        const uint8_t *entry = registers + index * 0x38;
        uint32_t address = 0, size = 0;
        uint32_t *setting = NULL;
        if (!read_self(entry + 0xc, &address, sizeof(address)) || address < 0x380c || address > 0x380f)
            continue;
        unsigned match = address - 0x380c;
        if (mode->settings[match] || !read_self(entry + 0x10, &size, sizeof(size)) || size != 1 ||
            !read_self(entry + 0x18, &setting, sizeof(setting)) ||
            !read_self(setting, &mode->values[match], sizeof(mode->values[match])))
            return false;
        mode->settings[match] = setting;
    }
    return mode->settings[0] && mode->settings[1] && mode->settings[2] && mode->settings[3];
}

static const uint8_t *sensor_modes(void)
{
    const uint8_t *rows = NULL;
    void *hal = dlopen("/usr/lib/hw/camera.qcom.so", RTLD_NOLOAD | RTLD_LAZY);
    if (!hal)
        return NULL;
    void *(*hardware)(void) = dlsym(hal, "_ZN4CamX11HwInterface11GetInstanceEv");
    void *(*module_for)(const void *, unsigned) = dlsym(hal, "_ZNK4CamX11HwInterface24GetImageSensorModuleDataEj");
    const uint8_t *(*resolution_for)(const void *) = dlsym(hal, "_ZNK4CamX15ImageSensorData17GetResolutionInfoEv");
    if (!hardware || !module_for || !resolution_for)
        goto out;

    const uint8_t *interface = hardware();
    const uint8_t *module = interface ? module_for(interface, 0) : NULL;
    const void *sensor = NULL;
    if (!module || !read_self(module + 0x18, &sensor, sizeof(sensor)) || !sensor)
        goto out;
    const uint8_t *resolution = resolution_for(sensor);
    unsigned modes = 0;
    if (!resolution || !read_self(resolution + 0xc, &modes, sizeof(modes)) || modes != 31 ||
        !read_self(resolution + 0x18, &rows, sizeof(rows)) || !rows)
        rows = NULL;
out:
    dlclose(hal);
    return rows;
}

struct timing_values {
    uint32_t table[2];
    double fps;
    uint32_t registers[4];
};

struct sensor_timing {
    unsigned mode;
    struct timing_values factory, integer;
};

/* The clock and readout geometry stay stock. Frame length is in sensor VTS
 * units of four lines. On the device an odd VTS rounded up to the next even
 * value in the 24 and 48 fps modes. Use even VTS values for these candidates. */
#define TIMING(hts, vts, rate) {{hts, (vts) * 4}, rate, {(hts) >> 8, (hts) & 255, (vts) >> 8, (vts) & 255}}
#define TUNE(hts, vts) TIMING(hts, vts, 300000000.0 / ((hts) * (vts) * 4))
static const struct sensor_timing rates[] = {
    [24] = {17, TIMING(1394, 2244, 23.97594), TUNE(1394, 2242)},
    [30] = {15, TIMING(1398, 1790, 29.97099), TUNE(1392, 1796)},
    [48] = {14, TIMING(1394, 1122, 47.95188), TUNE(1390, 1124)},
    [60] = {12, TIMING(1409, 888, 59.94283), TUNE(1392, 898)},
    [120] = {27, TIMING(692, 904, 119.89104), TUNE(692, 903)},
    [240] = {2, TIMING(692, 452, 240.0), TUNE(707, 442)},
};
#undef TUNE
#undef TIMING

static bool matches(const struct mode_data *mode, const struct timing_values *timing)
{
    return memcmp(mode->timing, timing->table, sizeof(mode->timing)) == 0 && mode->fps == timing->fps &&
           memcmp(mode->values, timing->registers, sizeof(mode->values)) == 0;
}

static bool write_timing(const struct mode_data *mode, const struct timing_values *timing)
{
    struct iovec source[6] = {{(void *)timing->table, sizeof(timing->table)}, {(void *)&timing->fps, sizeof(timing->fps)}};
    struct iovec dest[6] = {{(void *)(mode->row + 0x6c), sizeof(timing->table)}, {(void *)(mode->row + 0x88), sizeof(timing->fps)}};
    for (unsigned i = 0; i < 4; i++) {
        source[i + 2] = (struct iovec){(void *)&timing->registers[i], sizeof(uint32_t)};
        dest[i + 2] = (struct iovec){mode->settings[i], sizeof(uint32_t)};
    }
    return process_vm_writev(getpid(), source, 6, dest, 6, 0) == sizeof(*timing);
}

static unsigned requested_rate(void)
{
    int fd = open("/run/magicaction5-fps/timing-intent", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return 0;
    char content[8] = {0};
    ssize_t size = read(fd, content, sizeof(content));
    close(fd);
#define ML_FPS_INTENT(hz, full, stock, fraction, exact, sensor, selector) \
    if (size == sizeof(#hz "\n") - 1 && !memcmp(content, #hz "\n", sizeof(#hz "\n") - 1)) return hz;
    ML_FPS_RATES(ML_FPS_INTENT)
#undef ML_FPS_INTENT
    return 0;
}

static bool apply_timing(const struct mode_data *mode, const struct timing_values *factory,
                         const struct timing_values *integer, bool enabled)
{
    const struct timing_values *want = enabled ? integer : factory;
    const struct timing_values *have = enabled ? factory : integer;
    if (matches(mode, want))
        return true;
    if (!matches(mode, have))
        return false;
    if (write_timing(mode, want))
        return true;
    (void)write_timing(mode, have);
    return false;
}

static bool apply_rate(const uint8_t *rows, unsigned rate, unsigned selector, bool enabled)
{
    struct mode_data mode = {0};
    const struct sensor_timing *timing = &rates[rate];
    /* Night and the mode-0 120 fps stream keep their own crop and use the
     * validated rate's matching factory timing bytes. */
    unsigned sensor_mode = timing->mode;
    if (selector == ML_FPS_120_4_3_SELECTOR || selector == ml_night_sensor_selector(rate))
        sensor_mode = selector & 0xff;
    return read_mode(rows + sensor_mode * 0x2f0, &mode) &&
           apply_timing(&mode, &timing->factory, &timing->integer, enabled);
}

__attribute__((visibility("default")))
int configure_with_sensor_timing(const uint8_t *client, bool forced) __asm__(QMMF_CONFIGURE);

int configure_with_sensor_timing(const uint8_t *client, bool forced)
{
    int (*original)(const uint8_t *, bool) = dlsym(RTLD_NEXT, QMMF_CONFIGURE);
    if (!original)
        return -38;

    unsigned state = 0, selector = 0, fps_range[2] = {0};
    (void)read_self(client + 0x1c4, &state, sizeof(state));
    (void)read_self(client + 0xafc, &selector, sizeof(selector));
    (void)read_self(client + 0xaf4, fps_range, sizeof(fps_range));
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static unsigned active_rate, active_selector;
    unsigned intent = requested_rate();
    unsigned enable = ml_known_sensor_selector(intent, selector) &&
                      fps_range[0] == intent && fps_range[1] == intent ? intent : 0;
    unsigned enabled_selector = enable ? selector : 0;
    pthread_mutex_lock(&lock);
    if (enable != active_rate || enabled_selector != active_selector) {
        const uint8_t *rows = forced || (state != 3 && state != 4) ? NULL : sensor_modes();
        if (!rows || (active_rate && !apply_rate(rows, active_rate, active_selector, false))) {
            pthread_mutex_unlock(&lock);
            return -22;
        }
        active_rate = 0;
        active_selector = 0;
        if (enable && !apply_rate(rows, enable, enabled_selector, true)) {
            pthread_mutex_unlock(&lock);
            return -22;
        }
        active_rate = enable;
        active_selector = enabled_selector;
    }
    int result = original(client, forced);
    pthread_mutex_unlock(&lock);
    return result;
}
