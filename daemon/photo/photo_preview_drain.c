#define _GNU_SOURCE
#include "photo_preview_drain.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <spawn.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RUNTIME "/run/magicaction5-photo"
#define SERVICE "/usr/lib/libqmmf_recorder_service.so"
#define CLIENT "/usr/lib/libqmmf_recorder_client.so"
#define SOURCE "/usr/lib/gstreamer-1.0/libgstdjiqmmfsrc.so"
#define APP_DELETE "_ZN4qmmf8recorder8Recorder16DeleteVideoTrackEjj"
#define IMPL_DELETE "_ZN4qmmf8recorder12RecorderImpl16DeleteVideoTrackEjjj"
#define TRACK_DEINIT "_ZN4qmmf8recorder11TrackSource6DeInitEv"
#define BINDER_SELF "_ZN7android14IPCThreadState4selfEv"
#define BINDER_PID "_ZNK7android14IPCThreadState13getCallingPidEv"
#define EXPORTED __attribute__((visibility("default"), noinline))

enum {
    APP_DELETE_OFFSET = 0x129e0,
    SOURCE_DELETE_RETURN = 0x18a78,
    IMPL_DELETE_OFFSET = 0x2e960,
    SERVICE_DELETE_RETURN = 0x28bfc,
    TRACK_DEINIT_OFFSET = 0x40c20,
    SOURCE_DEINIT_RETURN = 0x40928,
    TRACK_STOPPED = 0xa0,
    TRACK_STOP_LOCK = 0xa8,
    TRACK_IDLE = 0x108,
    TRACK_IDLE_LOCK = 0x110,
    TRACK_BORROWED = 0x198,
    TRACK_BUFFER_LOCK = 0x200,
    NORMAL_ATTEMPTS = 32,
    PHOTO_ATTEMPTS = 64,
};

struct drain_request {
    uint32_t pid, session, track, attempt, acknowledged;
};

typedef int (*delete_fn)(void *, unsigned, unsigned);
struct client_delete {
    struct drain_request request;
    uint64_t deadline;
    int fd;
    void *recorder;
    delete_fn stock;
    bool deferred;
};

struct service_delete {
    int fd;
    uint32_t attempt;
};

static _Thread_local const struct service_delete *claimed;

static bool call_site(const void *address, const char *module, uintptr_t offset)
{
    Dl_info info = {0};
    return address && dladdr(address, &info) && info.dli_fname && !strcmp(info.dli_fname, module) &&
           (uintptr_t)address - (uintptr_t)info.dli_fbase == offset;
}

static void *native_function(const char *module, const char *symbol)
{
    /* GStreamer may load the recorder client in a local plugin scope. */
    void *handle = dlopen(module, RTLD_NOLOAD | RTLD_LAZY);
    if (!handle)
        return dlsym(RTLD_NEXT, symbol);
    void *result = dlsym(handle, symbol);
    dlclose(handle);
    return result;
}

static uint64_t now_ns(void)
{
    struct timespec clock;
    if (clock_gettime(CLOCK_MONOTONIC, &clock))
        return 0;
    return (uint64_t)clock.tv_sec * UINT64_C(1000000000) + (uint64_t)clock.tv_nsec;
}

static int open_runtime(void)
{
    int dir = open(RUNTIME, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir < 0)
        return -1;
    struct stat info;
    if (!fstat(dir, &info) && !info.st_uid && (info.st_mode & 0777) == 0700)
        return dir;
    close(dir);
    return -1;
}

static void request_name(char name[64], unsigned pid, unsigned session, unsigned track)
{
    snprintf(name, 64, "drain.%u.%u.%u", pid, session, track);
}

static bool owned_request(int fd, struct stat *info)
{
    return !fstat(fd, info) && S_ISREG(info->st_mode) && info->st_nlink == 1 &&
           !info->st_uid && (info->st_mode & 0777) == 0600;
}

static int attempt_delete(void *opaque, unsigned attempt, bool *deferred)
{
    struct client_delete *client = opaque;
    struct drain_request *request = &client->request;
    client->deferred = false;
    request->attempt = attempt;
    request->acknowledged = 0;
    if (pwrite(client->fd, request, sizeof(*request), 0) != sizeof(*request))
        return -EIO;
    int result = client->stock(client->recorder, request->session, request->track);
    uint32_t acknowledged;
    if (result == -EAGAIN && pread(client->fd, &acknowledged, sizeof(acknowledged),
                                  offsetof(struct drain_request, acknowledged)) == sizeof(acknowledged))
        *deferred = acknowledged == attempt;
    client->deferred = *deferred;
    return result;
}

static bool allow_return(void *opaque)
{
    struct client_delete *client = opaque;
    struct timespec pause = {.tv_nsec = client->request.attempt < NORMAL_ATTEMPTS ? 5000000 : 20000000};
    uint64_t now = now_ns();
    if (!now || now >= client->deadline)
        return false;
    nanosleep(&pause, NULL);
    now = now_ns();
    return now && now < client->deadline;
}

static bool recovery_ticket(int dir, unsigned pid, bool consume)
{
    char name[64];
    snprintf(name, sizeof(name), "drain-recover.%u", pid);
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    struct stat info;
    uint64_t deadline, now = now_ns();
    bool permitted = owned_request(fd, &info) && info.st_size == sizeof(deadline) &&
                     pread(fd, &deadline, sizeof(deadline), 0) == sizeof(deadline) &&
                     now && now < deadline && deadline - now <= UINT64_C(6000000000) &&
                     (!consume || !unlinkat(dir, name, 0));
    close(fd);
    return permitted;
}

static bool recover_photo_preview(int dir, unsigned pid)
{
    if (!recovery_ticket(dir, pid, true))
        return false;

    /* Photo control grants this only once the three M files have closed.
     * The transient job must survive stopping this process and must not
     * inherit the camera's LD_PRELOAD. */
    char expected[16], unit[64];
    snprintf(expected, sizeof(expected), "%u", pid);
    snprintf(unit, sizeof(unit), "--unit=magicaction5-preview-recover-%u", pid);
    char *args[] = {"timeout", "-k", "1", "2", "/usr/bin/systemd-run", "--quiet", "--no-block",
                    unit, "/bin/sh", "/data/magicaction5/video-log-runtime.sh", "preview-recover", expected, NULL};
    char *env[] = {"PATH=/bin:/usr/bin", NULL};
    pid_t child;
    if (posix_spawn(&child, "/usr/bin/timeout", NULL, NULL, args, env))
        return false;
    int status;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

EXPORTED int ml_app_track_delete(void *recorder, unsigned session, unsigned track) __asm__(APP_DELETE);
int ml_app_track_delete(void *recorder, unsigned session, unsigned track)
{
    static _Atomic(delete_fn) original;
    delete_fn stock = atomic_load(&original);
    if (!stock) {
        stock = (delete_fn)native_function(CLIENT, APP_DELETE);
        if (!stock || stock == ml_app_track_delete)
            return -ENOSYS;
        atomic_store(&original, stock);
    }
    uint64_t now = now_ns();
    if (!session || !track || !now ||
        !call_site(__builtin_extract_return_addr(__builtin_return_address(0)), SOURCE, SOURCE_DELETE_RETURN) ||
        !call_site((const void *)stock, CLIENT, APP_DELETE_OFFSET))
        return stock(recorder, session, track);

    int dir = open_runtime();
    if (dir < 0)
        return stock(recorder, session, track);
    unsigned pid = getpid();
    char name[64];
    request_name(name, pid, session, track);
    int fd = openat(dir, name, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    struct stat info;
    if (fd < 0 || !owned_request(fd, &info)) {
        if (fd >= 0)
            close(fd);
        close(dir);
        return stock(recorder, session, track);
    }
    if (flock(fd, LOCK_EX | LOCK_NB)) {
        close(fd);
        close(dir);
        return -EBUSY;
    }
    struct client_delete client = {
        .request = {.pid = pid, .session = session, .track = track},
        .fd = fd, .recorder = recorder, .stock = stock,
    };
    bool authorized = recovery_ticket(dir, pid, false);
    client.deadline = now + (authorized ? UINT64_C(650000000) : UINT64_C(160000000));
    int result = ftruncate(fd, sizeof(client.request)) == 0
               ? delete_after_drain(&client, authorized ? PHOTO_ATTEMPTS : NORMAL_ATTEMPTS,
                                    attempt_delete, allow_return) : -EIO;
    unlinkat(dir, name, 0);
    close(fd);
    bool fallback = result == -EAGAIN && client.deferred && !recover_photo_preview(dir, pid);
    close(dir);
    /* A confirmed deferral has never called native DeInit. If the client
     * cannot drain in time, retain the original timeout and recovery path.
     * Never repeat a native DeInit failure: it may already have removed its
     * consumer. The cleared claim makes this last call unguarded. */
    if (fallback)
        return stock(recorder, session, track);
    return result;
}

static int open_request(struct drain_request *request, unsigned session, unsigned track)
{
    /* The filename uses the Binder caller's PID, never a caller-supplied PID. */
    void *(*self)(void) = dlsym(RTLD_DEFAULT, BINDER_SELF);
    pid_t (*peer_pid)(const void *) = dlsym(RTLD_DEFAULT, BINDER_PID);
    void *ipc = self ? self() : NULL;
    pid_t peer = ipc && peer_pid ? peer_pid(ipc) : 0;
    if (peer <= 1)
        return -1;

    int dir = open_runtime();
    if (dir < 0)
        return -1;
    char name[64];
    request_name(name, peer, session, track);
    int fd = openat(dir, name, O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    close(dir);
    if (fd < 0)
        return -1;
    struct stat info;
    /* The app holds the exclusive lock until this synchronous call returns. */
    if (!owned_request(fd, &info) || info.st_size != sizeof(*request) ||
        !flock(fd, LOCK_EX | LOCK_NB) || errno != EWOULDBLOCK ||
        pread(fd, request, sizeof(*request), 0) != sizeof(*request) ||
        request->pid != (uint32_t)peer || request->session != session || request->track != track ||
        !request->attempt || request->attempt > PHOTO_ATTEMPTS) {
        close(fd);
        return -1;
    }
    return fd;
}

typedef int (*impl_fn)(void *, unsigned, unsigned, unsigned);

EXPORTED int ml_recorder_impl_delete(void *, unsigned, unsigned, unsigned) __asm__(IMPL_DELETE);
int ml_recorder_impl_delete(void *object, unsigned client, unsigned session, unsigned track)
{
    static _Atomic(impl_fn) original;
    impl_fn stock = atomic_load(&original);
    if (!stock) {
        stock = (impl_fn)native_function(SERVICE, IMPL_DELETE);
        if (!stock || stock == ml_recorder_impl_delete)
            return -ENOSYS;
        atomic_store(&original, stock);
    }
    struct drain_request request;
    int fd;
    if (claimed ||
        !call_site(__builtin_extract_return_addr(__builtin_return_address(0)), SERVICE, SERVICE_DELETE_RETURN) ||
        !call_site((const void *)stock, SERVICE, IMPL_DELETE_OFFSET) ||
        (fd = open_request(&request, session, track)) < 0)
        return stock(object, client, session, track);
    const struct service_delete scope = {.fd = fd, .attempt = request.attempt};
    claimed = &scope;
    int result = stock(object, client, session, track);
    claimed = NULL;
    close(fd);
    return result;
}

typedef int (*deinit_fn)(void *);

EXPORTED int ml_track_deinit(void *) __asm__(TRACK_DEINIT);
int ml_track_deinit(void *track)
{
    static _Atomic(deinit_fn) original;
    deinit_fn stock = atomic_load(&original);
    if (!stock) {
        stock = (deinit_fn)native_function(SERVICE, TRACK_DEINIT);
        if (!stock || stock == ml_track_deinit)
            return -ENOSYS;
        atomic_store(&original, stock);
    }
    if (!claimed || !track ||
        !call_site(__builtin_extract_return_addr(__builtin_return_address(0)), SERVICE, SOURCE_DEINIT_RETURN) ||
        !call_site((const void *)stock, SERVICE, TRACK_DEINIT_OFFSET))
        return stock(track);

    char *native = track;
    if (track_needs_drain((void *)(native + TRACK_STOP_LOCK), (const void *)(native + TRACK_STOPPED),
                          (void *)(native + TRACK_BUFFER_LOCK), (const void *)(native + TRACK_BORROWED),
                          (void *)(native + TRACK_IDLE_LOCK), (const void *)(native + TRACK_IDLE))) {
        /* Distinguish a retry that never entered stock teardown from a native
         * error after it has already removed the consumer. */
        if (pwrite(claimed->fd, &claimed->attempt, sizeof(claimed->attempt),
                   offsetof(struct drain_request, acknowledged)) != sizeof(claimed->attempt))
            return -EIO;
        return -EAGAIN;
    }
    return stock(track);
}
