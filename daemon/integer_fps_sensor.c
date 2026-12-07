#define _GNU_SOURCE

#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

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

static bool sensor_modes(struct mode_data *mode_60, struct mode_data *mode_30)
{
    bool result = false;
    void *hal = dlopen("/usr/lib/hw/camera.qcom.so", RTLD_NOLOAD | RTLD_LAZY);
    if (!hal)
        return result;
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
    const uint8_t *rows = NULL;
    if (!resolution || !read_self(resolution + 0xc, &modes, sizeof(modes)) || modes != 31 ||
        !read_self(resolution + 0x18, &rows, sizeof(rows)) || !rows)
        goto out;

    result = read_mode(rows + 12 * 0x2f0, mode_60) && read_mode(rows + 15 * 0x2f0, mode_30);
out:
    dlclose(hal);
    return result;
}

struct timing_values {
    uint32_t table[2];
    double fps;
    uint32_t registers[4];
};

static const struct timing_values factory_30 = {{1398, 7160}, 29.97099, {5, 118, 6, 254}};
static const struct timing_values factory_60 = {{1409, 3552}, 59.94283, {5, 129, 3, 120}};
static const struct timing_values integer_30 = {{1392, 7184}, 29.999616004915136, {5, 112, 7, 4}};
static const struct timing_values integer_60 = {{1392, 3592}, 59.99923200983027, {5, 112, 3, 130}};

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
    int fd = open("/run/magiclapse-fps/timing-intent", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return 0;
    char content[8] = {0};
    ssize_t size = read(fd, content, sizeof(content));
    close(fd);
    if (size == 3 && !memcmp(content, "30\n", 3))
        return 30;
    if (size == 3 && !memcmp(content, "60\n", 3))
        return 60;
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
    static unsigned active_rate;
    unsigned intent = requested_rate();
    unsigned enable = 0;
    if (intent == 30 && selector == 0x130f && fps_range[0] == 30 && fps_range[1] == 30)
        enable = 30;
    if (intent == 60 && selector == 0x130c && fps_range[0] == 60 && fps_range[1] == 60)
        enable = 60;
    pthread_mutex_lock(&lock);
    if (enable != active_rate) {
        struct mode_data mode_60 = {0}, mode_30 = {0};
        if (forced || (state != 3 && state != 4) || !sensor_modes(&mode_60, &mode_30) ||
            !apply_timing(&mode_60, &factory_60, &integer_60, enable == 60) ||
            !apply_timing(&mode_30, &factory_30, &integer_30, enable == 30)) {
            pthread_mutex_unlock(&lock);
            return -22;
        }
        active_rate = enable;
    }
    int result = original(client, forced);
    pthread_mutex_unlock(&lock);
    return result;
}
