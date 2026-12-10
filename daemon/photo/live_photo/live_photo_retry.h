#ifndef MAGICACTION5_LIVE_PHOTO_RETRY_H
#define MAGICACTION5_LIVE_PHOTO_RETRY_H

#include <errno.h>
#include <stdint.h>

struct ml_live_retry {
    uint64_t after;
    unsigned retries;
    int error;
};

static inline void ml_live_retry_failed(struct ml_live_retry *retry, int error, uint64_t now)
{
    switch (error) {
    case EAGAIN: case EBUSY: case EIO: case ENOBUFS: case ENOMEM: case EPIPE: case ETIMEDOUT:
        if (retry->retries < 2) {
            retry->after = now + ++retry->retries * UINT64_C(500000000);
            return;
        }
        break;
    }
    retry->error = error;
}

#endif
