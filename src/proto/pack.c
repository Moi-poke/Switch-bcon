// pack.c -- 写像表の実装 (spec §11)。分岐レス・副作用なし。
#include "pack.h"

#ifdef PICO_ON_DEVICE
#include "pico.h"
#define BCON_PACK_FN(fn) __not_in_flash_func(fn)
#else
#define BCON_PACK_FN(fn) fn
#endif

void BCON_PACK_FN(ctrl_pack_btn3)(const ctrl_state_t *st, uint8_t out3[3]) {
    uint32_t b = (st != NULL) ? st->buttons : 0u;
    /* Branchless bit extraction matching VIIPER -> Switch 3B layout:
     * b0: Y(2)->0, X(3)->1, B(0)->2, A(1)->3, R(4)->6, ZR(5)->7
     * b1: MINUS(14)->0, PLUS(6)->1, RSTICK(7)->2, LSTICK(15)->3, HOME(16)->4, CAPTURE(17)->5
     * b2: DOWN(8)->0, UP(11)->1, RIGHT(9)->2, LEFT(10)->3, L(12)->6, ZL(13)->7
     */
    uint32_t b0 = ((b >> 2) & 0x03u)       /* Y(2)->0, X(3)->1 */
                | ((b & 0x03u) << 2)       /* B(0)->2, A(1)->3 */
                | ((b & 0x30u) << 2);      /* R(4)->6, ZR(5)->7 */
    uint32_t b1 = ((b >> 14) & 0x01u)      /* MINUS(14)->0 */
                | ((b >> 5) & 0x06u)       /* PLUS(6)->1, RSTICK(7)->2 */
                | ((b >> 12) & 0x38u);     /* LSTICK(15)->3, HOME(16)->4, CAPTURE(17)->5 */
    uint32_t b2 = ((b >> 8) & 0x01u)       /* DOWN(8)->0 */
                | ((b >> 10) & 0x02u)      /* UP(11)->1 */
                | ((b >> 7) & 0x0Cu)       /* RIGHT(9)->2, LEFT(10)->3 */
                | ((b >> 6) & 0xC0u);      /* L(12)->6, ZL(13)->7 */
    out3[0] = (uint8_t)b0;
    out3[1] = (uint8_t)b1;
    out3[2] = (uint8_t)b2;
}

void BCON_PACK_FN(pack_stick_12bit)(uint16_t x12, uint16_t y12, uint8_t out3[3]) {
    uint16_t x = x12 & 0x0FFFu;
    uint16_t y = (uint16_t)(4096u - (y12 & 0x0FFFu));
    if (y > 4095u) y = 4095u;
    out3[0] = (uint8_t)(x & 0xFFu);
    out3[1] = (uint8_t)(((x >> 8) & 0x0Fu) | ((y & 0x0Fu) << 4));
    out3[2] = (uint8_t)((y >> 4) & 0xFFu);
}
