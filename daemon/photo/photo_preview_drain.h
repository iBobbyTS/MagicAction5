#ifndef ML_PHOTO_PREVIEW_DRAIN_H
#define ML_PHOTO_PREVIEW_DRAIN_H

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

/* A stopped track can still have one of its buffers in the client. Inspect
 * the original state under its locks, without waiting while holding any. */
static inline bool track_needs_drain(pthread_mutex_t *stop_lock, const uint8_t *stopped,
        pthread_mutex_t *buffer_lock, const uint64_t *borrowed, pthread_mutex_t *idle_lock,
        const uint8_t *idle)
{
    if (pthread_mutex_trylock(stop_lock))
        return true;
    bool pending = *stopped;
    if (pending && !pthread_mutex_trylock(buffer_lock)) {
        if (!*borrowed && !pthread_mutex_trylock(idle_lock)) {
            pending = !*idle;
            pthread_mutex_unlock(idle_lock);
        }
        pthread_mutex_unlock(buffer_lock);
    }
    pthread_mutex_unlock(stop_lock);
    return pending;
}

static inline int delete_after_drain(void *context, unsigned maximum,
        int (*attempt)(void *, unsigned, bool *),
        bool (*wait_for_return)(void *))
{
    for (unsigned number = 1; ; ++number) {
        bool deferred = false;
        int result = attempt(context, number, &deferred);
        if (result != -EAGAIN || !deferred || number == maximum || !wait_for_return(context))
            return result;
    }
}

#endif
