#ifndef MAGICACTION5_LIVE_PHOTO_MOVIE_H
#define MAGICACTION5_LIVE_PHOTO_MOVIE_H

#include "live_photo_cache.h"

struct ml_live_movie;

/* A completed seekable MOV is written to the caller's staging path.
 * This API is owned by one media worker and never called on the sensor thread.
 */
struct ml_live_movie *ml_live_movie_open(const char *path);
int ml_live_movie_append(struct ml_live_movie *movie, const struct ml_live_au *unit,
                         uint64_t pts_ns, uint64_t duration_ns);
int ml_live_movie_close(struct ml_live_movie *movie, int finish);

#endif
