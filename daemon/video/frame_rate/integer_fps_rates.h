#ifndef MAGICACTION5_INTEGER_FPS_RATES_H
#define MAGICACTION5_INTEGER_FPS_RATES_H

/* AC204 Normal Video: rate, group suffixes, format enums,
 * sensor table index and the observed DjiPickSensorMode selector.
 * The selector includes a stock profile flag byte as well as the index. */
#define ML_FPS_240_EXACT_ENUM 12
#define ML_FPS_RATES(X) \
    X(24, 2400, 2397, 1, 13, 17, 0x1511) \
    X(30, 3000, 2997, 3, 14, 15, 0x130f) \
    X(48, 4800, 4795, 4, 15, 14, 0x150e) \
    X(60, 6000, 5994, 6, 16, 12, 0x130c) \
    X(120, 12000, 11988, 7, 24, 27, 0x041b) \
    X(240, 24000, 23976, 8, ML_FPS_240_EXACT_ENUM, 2, 0x0402)

#define ML_FPS_1080P 0x0a
#define ML_FPS_120_4_3_SELECTOR 0x0400
#define ML_FPS_NIGHT 0x28
#define ML_FPS_TRACK 0x34
#define ML_FPS_SLOW 0
#define ML_FPS_TIMELAPSE 2
#define ML_FPS_HYPERLAPSE 0x0a

/* Resolution enum, factory stream group prefix, full-height sensor readout. */
#define ML_FPS_GEOMETRIES(X) \
    X(0x0a, "video_1920x1080_", 0) \
    X(0x10, "video_3840x2160_", 0) \
    X(0x2d, "video_2688x1512_", 0) \
    X(0x5f, "video_2688x2016_", 1) \
    X(0x67, "video_3840x2880_", 1)

static inline int ml_integer_geometry(unsigned resolution)
{
    switch (resolution) {
#define ML_FPS_GEOMETRY(code, prefix, full_height) case code:
        ML_FPS_GEOMETRIES(ML_FPS_GEOMETRY)
#undef ML_FPS_GEOMETRY
        return 1;
    default:
        return 0;
    }
}

static inline int ml_integer_fps(unsigned hz)
{
    switch (hz) {
#define ML_FPS_CASE(hz, full, stock, fraction, exact, sensor, selector) case hz:
        ML_FPS_RATES(ML_FPS_CASE)
#undef ML_FPS_CASE
        return 1;
    default:
        return 0;
    }
}

static inline int ml_integer_format(unsigned resolution, unsigned hz)
{
    return ml_integer_geometry(resolution) && ml_integer_fps(hz) &&
           (hz != 240 || resolution == ML_FPS_1080P);
}

static inline int ml_fps_mode_format(int mode, unsigned size, unsigned hz)
{
    int wide = size == 0x0a || size == 0x10 || size == 0x2d;
    int standard_rate = hz == 24 || hz == 30 || hz == 48 || hz == 60;
    switch (mode) {
    case 1: return ml_integer_format(size, hz);
    case ML_FPS_NIGHT: return wide && standard_rate;
    case ML_FPS_TRACK:
        return (size == 0x0a || size == 0x2d || size == 0x42 || size == 0x43) && standard_rate;
    case ML_FPS_SLOW: return (wide && hz == 120) || (size == 0x0a && hz == 240);
    case ML_FPS_TIMELAPSE: return (wide || size == 0x67) && hz == 30;
    case ML_FPS_HYPERLAPSE: return wide && hz == 30;
    default: return 0;
    }
}

static inline unsigned ml_sensor_selector(unsigned hz)
{
    switch (hz) {
#define ML_FPS_SELECTOR(hz, full, stock, fraction, exact, sensor, selector) case hz: return selector;
        ML_FPS_RATES(ML_FPS_SELECTOR)
#undef ML_FPS_SELECTOR
    default:
        return 0;
    }
}

static inline unsigned ml_night_sensor_selector(unsigned hz)
{
    switch (hz) {
    case 24: return 0x1519;
    case 30: return 0x1317;
    case 48: return 0x151e;
    case 60: return 0x131a;
    default: return 0;
    }
}

static inline int ml_known_sensor_selector(unsigned hz, unsigned selector)
{
    unsigned expected = ml_sensor_selector(hz);
    return (expected && selector == expected) ||
           (expected && ml_night_sensor_selector(hz) == selector && selector) ||
           (hz == 120 && selector == ML_FPS_120_4_3_SELECTOR);
}

#endif
