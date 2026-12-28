// switch_timer.h -- Switch 0x30/0x21 レポート用 5ms タイマバイト生成器 (純粋・header-only)。
// 有線USB (usb_wired.c) と無線BT (hid.c) で共有する。
//
// 不変条件:
// - 通常間隔 (>=5ms): 5.000ms/tick の厳密な差分積算でドリフトを起こさない。
// - 高頻度送出 (<5ms): 同値重複 (delta=0) と逆行 (delta=255) を防ぐため +1 進め、
//   基準時刻を現在時刻へ揃えて次の通常間隔から厳密 5ms/tick へ即復帰する (時刻借金なし)。
// - 32-bit us カウンタのラップおよび 8-bit 値のラップに安全。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t ref_us;
    uint8_t  val;
    bool     inited;
} switch_timer_t;

static inline void switch_timer_reset(switch_timer_t *st)
{
    if (st != NULL) {
        st->ref_us = 0u;
        st->val = 0u;
        st->inited = false;
    }
}

static inline uint8_t switch_timer_next_us(switch_timer_t *st, uint32_t now_us)
{
    if (!st->inited) {
        st->ref_us = now_us;
        st->val = (uint8_t)((now_us / 5000u) & 0xFFu);
        st->inited = true;
        return st->val;
    }
    uint32_t delta = (uint32_t)(now_us - st->ref_us);
    if (delta >= 250000u) {
        uint32_t steps = delta / 5000u;
        st->ref_us += steps * 5000u;
        st->val = (uint8_t)(st->val + steps);
    } else if (delta >= 5000u) {
        do {
            delta -= 5000u;
            st->ref_us += 5000u;
            st->val++;
        } while (delta >= 5000u);
    } else {
        /* 5ms未満の連続送出: 同値(delta=0)も逆行(delta=255)も出さず+1進め、
         * ref_usを現在時刻へ揃えて次の通常間隔から厳密5ms/tickへ即復帰する。 */
        st->ref_us = now_us;
        st->val++;
    }
    return st->val;
}
