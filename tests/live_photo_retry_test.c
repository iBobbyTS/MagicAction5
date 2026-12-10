#include "../daemon/photo/live_photo/live_photo_retry.h"

#include <assert.h>

int main(void)
{
    struct ml_live_retry retry = {0};
    ml_live_retry_failed(&retry, ENOMEM, 10);
    assert(retry.retries == 1 && retry.after == UINT64_C(500000010) && !retry.error);
    ml_live_retry_failed(&retry, EIO, retry.after);
    assert(retry.retries == 2 && retry.after == UINT64_C(1500000010) && !retry.error);
    ml_live_retry_failed(&retry, ETIMEDOUT, retry.after);
    assert(retry.retries == 2 && retry.error == ETIMEDOUT);

    retry = (struct ml_live_retry){0};
    ml_live_retry_failed(&retry, ENOTSUP, 10);
    assert(retry.retries == 0 && !retry.after && retry.error == ENOTSUP);
    return 0;
}
