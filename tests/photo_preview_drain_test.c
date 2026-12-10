#include "../daemon/photo/photo_preview_drain.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>

struct fixture {
    pthread_mutex_t stop_lock, buffer_lock, idle_lock;
    uint8_t stopped, idle;
    uint64_t borrowed;
    unsigned attempts, destructive_calls, yields, release_at, max_yields;
    unsigned max_attempts;
    int native_result;
    bool preflight;
};

static int attempt(void *opaque, unsigned number, bool *deferred)
{
    struct fixture *fixture = opaque;
    assert(++fixture->attempts == number);
    if (fixture->preflight && track_needs_drain(&fixture->stop_lock, &fixture->stopped,
            &fixture->buffer_lock, &fixture->borrowed, &fixture->idle_lock, &fixture->idle)) {
        *deferred = true;
        return -EAGAIN;
    }
    ++fixture->destructive_calls;
    return fixture->native_result;
}

static bool yield(void *opaque)
{
    struct fixture *fixture = opaque;
    if (++fixture->yields == fixture->release_at) {
        pthread_mutex_lock(&fixture->buffer_lock);
        pthread_mutex_lock(&fixture->idle_lock);
        fixture->borrowed = 0;
        fixture->idle = 1;
        pthread_mutex_unlock(&fixture->idle_lock);
        pthread_mutex_unlock(&fixture->buffer_lock);
    }
    return fixture->yields < fixture->max_yields;
}

static void check(struct fixture f, int expected, unsigned attempts, unsigned deletes)
{
    assert(!pthread_mutex_init(&f.stop_lock, NULL));
    assert(!pthread_mutex_init(&f.buffer_lock, NULL));
    assert(!pthread_mutex_init(&f.idle_lock, NULL));
    unsigned maximum = f.max_attempts ? f.max_attempts : 32;
    assert(delete_after_drain(&f, maximum, attempt, yield) == expected);
    assert(f.attempts == attempts && f.destructive_calls == deletes);
    assert(!pthread_mutex_destroy(&f.idle_lock));
    assert(!pthread_mutex_destroy(&f.buffer_lock));
    assert(!pthread_mutex_destroy(&f.stop_lock));
}

int main(void)
{
    check((struct fixture){.preflight = true, .stopped = 1, .idle = 1}, 0, 1, 1);
    check((struct fixture){.preflight = true, .stopped = 1, .borrowed = 1,
                          .release_at = 3, .max_yields = 24}, 0, 4, 1);
    check((struct fixture){.preflight = true, .stopped = 1, .borrowed = 1,
                          .release_at = 40, .max_yields = 63, .max_attempts = 64}, 0, 41, 1);
    check((struct fixture){.preflight = true, .stopped = 1, .idle = 1, .borrowed = 1,
                          .max_yields = 7}, -EAGAIN, 7, 0);
    check((struct fixture){.preflight = true, .stopped = 1, .max_yields = 80}, -EAGAIN, 32, 0);
    check((struct fixture){.preflight = true, .stopped = 1, .idle = 1,
                          .native_result = -ETIMEDOUT}, -ETIMEDOUT, 1, 1);
    check((struct fixture){.preflight = true, .stopped = 1, .idle = 1,
                          .native_result = -EAGAIN}, -EAGAIN, 1, 1);
    check((struct fixture){.preflight = false, .stopped = 1, .borrowed = 1}, 0, 1, 1);
    check((struct fixture){.preflight = true, .stopped = 0, .borrowed = 1}, 0, 1, 1);
    return 0;
}
