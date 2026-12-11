/* AC204 10.00.16.13 ImageLoader ABI. Forward DNG JPEG and HEIC thumbnail
   pixels through an ephemeral MPF carrier; keep stock resize/rotation. */
#define _GNU_SOURCE
#include "dng_preview.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#ifndef ML_DNG_SCRATCH
#define ML_DNG_SCRATCH "/run"
#endif
#define LOAD_ERROR (-1001)
#define MAX_PENDING 12

typedef void (*Done)(uint32_t id, int status);
struct Request {
    char path[256];
    uint32_t source, width, height, format, rotation, reserved;
    Done done;
};
struct Loader {
    int (*start)(void *);
    int (*request)(void *, uint32_t, const struct Request *);
    int (*get)(void *, uint32_t, void *);
    int (*put)(void *, uint32_t);
    int (*destroy)(void *);
};
struct Wrapper { struct Loader api; struct Loader *stock; };
_Static_assert(offsetof(struct Request, done) == 0x118, "stock request callback ABI");
_Static_assert(sizeof(struct Request) == 0x120, "stock request size");
_Static_assert(offsetof(struct Loader, request) == 8, "stock request slot");

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    struct Wrapper *owner;
    uint32_t id;
    Done done;
    char path[256];
} pending[MAX_PENDING];

static int write_all(int fd, const unsigned char *p, size_t size) {
    while (size) {
        ssize_t n = write(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        size -= n;
    }
    return 0;
}

static void le32(unsigned char *p, uint32_t value) {
    for (unsigned i = 0; i < 4; i++) p[i] = value >> (i * 8);
}

static int write_mpf(int fd, const struct MlDngPreview *jpg) {
    /* Match the stock little-endian MP Index: five tags, two MPEntries and
       an empty UID list. The first APP2 is ours; no metadata from the DNG
       controls the MP Index. Both pictures use the original JPEG bytes. */
    unsigned char header[184] = {
        0xff,0xd8, 0xff,0xe2,0,0xb4, 'M','P','F',0, 'I','I',42,0,8,0,0,0, 5,0,
        0,0xb0,7,0,4,0,0,0,'0','1','0','0',
        1,0xb0,4,0,1,0,0,0,2,0,0,0,
        2,0xb0,7,0,32,0,0,0,74,0,0,0,
        3,0xb0,7,0,66,0,0,0,106,0,0,0,
        4,0xb0,4,0,1,0,0,0,1,0,0,0,
        0,0,0,0,
        0,0,3,0xa0, 0,0,0,0, 0,0,0,0, 2,0,1,0,
        1,0,1,0x40, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    };
    uint32_t primary = sizeof(header) + jpg->size - 2;
    le32(header + 88, primary);
    le32(header + 104, (uint32_t)jpg->size);
    le32(header + 108, primary - 10); /* offset relative to MP TIFF header */
    if (write_all(fd, header, sizeof(header)) || write_all(fd, jpg->jpeg + 2, jpg->size - 2)) return -1;
    return write_all(fd, jpg->jpeg, jpg->size);
}

static void preview_done(uint32_t id, int status) {
    Done done = NULL;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < MAX_PENDING; i++) {
        if (pending[i].owner && pending[i].id == id) {
            unlink(pending[i].path);
            done = pending[i].done;
            pending[i].owner = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&lock);
    if (done) done(id, status);
}

static int request_image(void *self, uint32_t id, const struct Request *request) {
    struct Wrapper *w = self;
    if (!request) return w->stock->request(w->stock, id, request);
    size_t length = strnlen(request->path, sizeof(request->path));
    if (length == sizeof(request->path)) return LOAD_ERROR;
    int dng = length >= 4 && !strcasecmp(request->path + length - 4, ".dng");
    static const char heic_root[] = "/mnt/media_rw/emulated/DCIM/DJI_";
    int heic = length >= sizeof(heic_root) + 5 && !strcasecmp(request->path + length - 5, ".heic") &&
               !strncmp(request->path, heic_root, sizeof(heic_root) - 1);
    if (!dng && !heic)
        return w->stock->request(w->stock, id, request);
    /* The matched GUI uses source 0 for album bitmaps. Its separate direct
       source path is not the MPF preview decoder. */
    if (!id || !request->done || request->source != 0 || request->path[0] != '/') return LOAD_ERROR;

    int src = open(request->path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (src < 0) return LOAD_ERROR;
    struct MlDngPreview jpg;
    int rc = heic ? ml_heic_read_preview(src, &jpg) : ml_dng_read_preview(src, &jpg);
    close(src);
    if (rc) return LOAD_ERROR;

    char path[] = ML_DNG_SCRATCH "/ma5-raw-preview-XXXXXX.jpg";
    _Static_assert(sizeof(path) <= sizeof(request->path), "stock URL capacity");
    int fd = mkstemps(path, 4);
    rc = fd < 0 ? -1 : write_mpf(fd, &jpg);
    free(jpg.jpeg);
    if (fd < 0) return LOAD_ERROR;
    if (close(fd) || rc) {
        unlink(path);
        return LOAD_ERROR;
    }

    int slot = -1, duplicate = 0;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < MAX_PENDING; i++) {
        if (!pending[i].owner && slot < 0) slot = (int)i;
        if (pending[i].owner && pending[i].id == id) duplicate = 1;
    }
    if (!duplicate && slot >= 0) {
        pending[slot].owner = w;
        pending[slot].id = id;
        pending[slot].done = request->done;
        memcpy(pending[slot].path, path, sizeof(path));
    }
    pthread_mutex_unlock(&lock);
    if (duplicate || slot < 0) {
        unlink(path);
        return LOAD_ERROR;
    }

    struct Request forwarded = *request;
    memset(forwarded.path, 0, sizeof(forwarded.path));
    memcpy(forwarded.path, path, sizeof(path));
    forwarded.done = preview_done;
    rc = w->stock->request(w->stock, id, &forwarded);
    if (rc) {
        pthread_mutex_lock(&lock);
        if (pending[slot].owner == w && !strcmp(pending[slot].path, path)) {
            unlink(path);
            pending[slot].owner = NULL;
        }
        pthread_mutex_unlock(&lock);
    }
    return rc;
}

static int start_loader(void *self) {
    struct Wrapper *w = self;
    return w->stock->start(w->stock);
}
static int get_image(void *self, uint32_t id, void *out) {
    struct Wrapper *w = self;
    return w->stock->get(w->stock, id, out);
}
static int put_image(void *self, uint32_t id) {
    struct Wrapper *w = self;
    return w->stock->put(w->stock, id);
}
static int destroy_loader(void *self) {
    struct Wrapper *w = self;
    int rc = w->stock->destroy(w->stock);
    if (rc) return rc;
    pthread_mutex_lock(&lock);
    for (unsigned i = 0; i < MAX_PENDING; i++) {
        if (pending[i].owner == w) {
            unlink(pending[i].path);
            pending[i].owner = NULL;
        }
    }
    pthread_mutex_unlock(&lock);
    free(w);
    return rc;
}

void ml_dng_wrap_loader(void **interface) {
    struct Loader *stock = *interface;
    if (!stock || !stock->start || !stock->request || !stock->get || !stock->put || !stock->destroy) return;
    struct Wrapper *w = malloc(sizeof(*w));
    if (!w) return;
    *w = (struct Wrapper){{start_loader, request_image, get_image, put_image, destroy_loader}, stock};
    *interface = &w->api;
}
