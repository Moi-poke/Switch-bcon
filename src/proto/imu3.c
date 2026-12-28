#include <string.h>

#include "imu3.h"

#ifdef PICO_ON_DEVICE
#include "pico.h"
#define BCON_IMU3_FN(fn) __not_in_flash_func(fn)
#else
#define BCON_IMU3_FN(fn) fn
#endif

static const int16_t k_static_sample[IMU3_AXES] = {
    0, 0, 0x1000, 0, 0, 0
};

static inline uint8_t ring_idx(uint8_t head, uint8_t off)
{
    uint8_t idx = (uint8_t)(head + off);
    if (idx >= IMU3_PENDING_MAX) {
        idx = (uint8_t)(idx - IMU3_PENDING_MAX);
    }
    return idx;
}

static inline int32_t sat_add_i32(int32_t a, int32_t b)
{
    int64_t s = (int64_t)a + (int64_t)b;
    if (s > 2147483647LL) return 2147483647;
    if (s < -2147483648LL) return (-2147483647 - 1);
    return (int32_t)s;
}

void imu3_reset(imu3_pending_t *p)
{
    if (p == NULL) {
        return;
    }
    memset(p, 0, sizeof(*p));
}

void BCON_IMU3_FN(imu3_push)(imu3_pending_t *p, const int16_t sample[IMU3_AXES])
{
    uint8_t slot;
    if (p == NULL || sample == NULL) {
        return;
    }
    if (p->n < IMU3_PENDING_MAX) {
        slot = ring_idx(p->head, p->n);
        memcpy(p->buf[slot], sample, sizeof(p->buf[0]));
        p->n++;
    } else {
        /* O(1) ring overwrite: fold oldest gyro into old_gyro_sum, advance head. */
        const int16_t *oldest = p->buf[p->head];
        p->old_gyro_sum[0] = sat_add_i32(p->old_gyro_sum[0], oldest[3]);
        p->old_gyro_sum[1] = sat_add_i32(p->old_gyro_sum[1], oldest[4]);
        p->old_gyro_sum[2] = sat_add_i32(p->old_gyro_sum[2], oldest[5]);
        memcpy(p->buf[p->head], sample, sizeof(p->buf[0]));
        p->head = ring_idx(p->head, 1u);
    }
    memcpy(p->latest, sample, sizeof(p->latest));
    p->frames++;
    p->pending++;
    p->valid = true;
}

static inline int32_t clamp_i16_carry(int32_t v, int16_t *out)
{
    if (v > 32767) {
        *out = 32767;
        return v - 32767;
    }
    if (v < -32768) {
        *out = -32768;
        return v + 32768;
    }
    *out = (int16_t)v;
    return 0;
}

/* Emit one gyro axis (g=0..2 -> axis=3..5) of the three bins, carrying int16
 * overflow into the next slot. */
static void emit_gyro_axis(const int32_t bins[IMU3_SLOTS][3],
                           int16_t out3[IMU3_SLOTS][IMU3_AXES],
                           int g, uint32_t *clipped)
{
    int k;
    int32_t carry = 0;
    for (k = 0; k < IMU3_SLOTS; k++) {
        int16_t v;
        carry = clamp_i16_carry(sat_add_i32(bins[k][g], carry), &v);
        out3[k][3 + g] = v;
    }
    if (carry != 0) {
        (*clipped)++;
    }
}

static inline void clear_pending(imu3_pending_t *p)
{
    p->head = 0u;
    p->n = 0u;
    p->pending = 0u;
    p->old_gyro_sum[0] = 0;
    p->old_gyro_sum[1] = 0;
    p->old_gyro_sum[2] = 0;
}

bool BCON_IMU3_FN(imu3_take)(imu3_pending_t *p, int16_t out3[IMU3_SLOTS][IMU3_AXES],
                             int16_t out[IMU3_AXES])
{
    int k;

    if (p == NULL || out3 == NULL || out == NULL) {
        return false;
    }
    if (!p->valid) {
        memset(out3, 0, sizeof(int16_t) * IMU3_SLOTS * IMU3_AXES);
        memset(out, 0, sizeof(int16_t) * IMU3_AXES);
        clear_pending(p);
        return false;
    }

    memcpy(out, p->latest, sizeof(p->latest));

    if (p->pending == 0u) {
        for (k = 0; k < IMU3_SLOTS; k++) {
            out3[k][0] = p->latest[0];
            out3[k][1] = p->latest[1];
            out3[k][2] = p->latest[2];
            out3[k][3] = 0;
            out3[k][4] = 0;
            out3[k][5] = 0;
        }
        clear_pending(p);
        return true;
    }

    if (p->pending == 3u && p->n == 3u) {
        /* Nominal 200Hz path: three fresh samples -> byte-identical slots. */
        for (k = 0; k < IMU3_SLOTS; k++) {
            memcpy(out3[k], p->buf[ring_idx(p->head, (uint8_t)k)], sizeof(out3[k]));
        }
    } else if (p->pending < 3u) {
        /* Short window: keep received gyro in arrival order, zero-pad the
         * missing time, and hold the current accel in every slot. */
        for (k = 0; k < IMU3_SLOTS; k++) {
            out3[k][0] = p->latest[0];
            out3[k][1] = p->latest[1];
            out3[k][2] = p->latest[2];
            if (k < (int)p->pending) {
                const int16_t *src = p->buf[ring_idx(p->head, (uint8_t)k)];
                out3[k][3] = src[3];
                out3[k][4] = src[4];
                out3[k][5] = src[5];
            } else {
                out3[k][3] = 0;
                out3[k][4] = 0;
                out3[k][5] = 0;
            }
        }
    } else {
        /* More than three arrivals since the last report: fold older gyro into
         * slot 0 and keep newest two samples in slots 1/2. */
        int32_t bins[IMU3_SLOTS][3];
        uint8_t old_n = (uint8_t)(p->n - 2u);
        const int16_t *s1 = p->buf[ring_idx(p->head, (uint8_t)(p->n - 2u))];
        const int16_t *s2 = p->buf[ring_idx(p->head, (uint8_t)(p->n - 1u))];
        bins[0][0] = p->old_gyro_sum[0];
        bins[0][1] = p->old_gyro_sum[1];
        bins[0][2] = p->old_gyro_sum[2];
        for (k = 0; k < (int)old_n; k++) {
            const int16_t *src = p->buf[ring_idx(p->head, (uint8_t)k)];
            bins[0][0] = sat_add_i32(bins[0][0], src[3]);
            bins[0][1] = sat_add_i32(bins[0][1], src[4]);
            bins[0][2] = sat_add_i32(bins[0][2], src[5]);
        }
        bins[1][0] = s1[3];
        bins[1][1] = s1[4];
        bins[1][2] = s1[5];
        bins[2][0] = s2[3];
        bins[2][1] = s2[4];
        bins[2][2] = s2[5];
        for (k = 0; k < IMU3_SLOTS; k++) {
            out3[k][0] = p->latest[0];
            out3[k][1] = p->latest[1];
            out3[k][2] = p->latest[2];
        }
        emit_gyro_axis(bins, out3, 0, &p->clipped);
        emit_gyro_axis(bins, out3, 1, &p->clipped);
        emit_gyro_axis(bins, out3, 2, &p->clipped);
    }

    clear_pending(p);
    return true;
}

void imu3_drop_pending(imu3_pending_t *p)
{
    if (p == NULL) {
        return;
    }
    clear_pending(p);
}

void imu3_set_static(imu3_pending_t *p)
{
    if (p == NULL) {
        return;
    }
    memcpy(p->latest, k_static_sample, sizeof(p->latest));
    p->valid = true;
    clear_pending(p);
}

void imu3_requeue(imu3_pending_t *p,
                  const int16_t slots[IMU3_SLOTS][IMU3_AXES])
{
    int16_t combined[IMU3_SLOTS + IMU3_PENDING_MAX][IMU3_AXES];
    int total;
    int folded;
    int k;

    if (p == NULL || slots == NULL) {
        return;
    }
    total = IMU3_SLOTS + (int)p->n;
    for (k = 0; k < IMU3_SLOTS; k++) {
        memcpy(combined[k], slots[k], sizeof(combined[0]));
    }
    for (k = 0; k < (int)p->n; k++) {
        memcpy(combined[IMU3_SLOTS + k], p->buf[ring_idx(p->head, (uint8_t)k)],
               sizeof(combined[0]));
    }
    folded = (total > IMU3_PENDING_MAX) ? (total - IMU3_PENDING_MAX) : 0;
    for (k = 0; k < folded; k++) {
        p->old_gyro_sum[0] = sat_add_i32(p->old_gyro_sum[0], combined[k][3]);
        p->old_gyro_sum[1] = sat_add_i32(p->old_gyro_sum[1], combined[k][4]);
        p->old_gyro_sum[2] = sat_add_i32(p->old_gyro_sum[2], combined[k][5]);
    }
    p->head = 0u;
    p->n = (uint8_t)(total - folded);
    memcpy(&p->buf[0][0], &combined[folded][0],
           sizeof(p->buf[0]) * p->n);
    p->pending += IMU3_SLOTS;
    p->valid = true;
}
