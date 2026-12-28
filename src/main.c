// PC →(UART1)→ Pico →(USB-HID / Classic BT)→ Switch 1。BLEはwake取込再生のみ。
//
// 構成:
//   Core1: UART1 DMA排出＋v3 parser＋mutex pushのみ (PoC確定)。
//          STATE適用は state_accept (UNSUPPORTED時のみfalse)、NEUTRALは常時。
//          STATE以外の受信frameは inbox (8slot) へ。Flash/USB/BT禁止。
//   Core0: BTstack run loop＋TinyUSB＋CYW43 (wakeconと同lib・同初期化順)。
//          1ms timerで inbox drain→dispatch→FX実行→outbox flush→pack→usb。
//          無線の要否は WIRED_MODE (Flash保存) で管理 (link_radio_update)。
// 合成Flash試験 (PoC) は廃止。TLV実書込がFlash活動になる。

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "pico/mutex.h"
#include "pico/flash.h"
#include "pico/bootrom.h"
#include "pico/unique_id.h"
#include "pico/cyw43_arch.h"
#include "hardware/uart.h"
#include "hardware/dma.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "hardware/watchdog.h"
#include "hardware/exception.h" // HardFault報告の掛け替えに使用
#include "btstack.h"
#include "btstack_tlv_flash_bank.h"
#include "classic/btstack_link_key_db_tlv.h"
#include "pico/btstack_flash_bank.h"

#include "protocol.h"
#include "imu3.h"
#include "baud.h"
#include "dispatch.h"
#include "pack.h"
#include "pokecon.h"
#include "spi.h"
#include "usb_wired.h"
#include "usb_hid.h" // usb_set_role (dep-free header, no tusb/btstack)
#include "usb_cdc.h" // CDC poll/write (dep-free header, no tusb/btstack)
#if IMU_DUMMY
#include "usb/imu_dummy.h" // Phase 0 実験のLOG行トリガのみ (ON時のみ)
#endif
#include "bt/hid.h"
#include "bt/link.h"
#include "bt/store.h"
#include "bt/personality.h"
#include "bt/cap.h"
#include "bt/switch_hid.h"
#include "bt/bt_compat.h"

// USB profileは実行時選択 (単一UF2。起動時1回・tud_init前に確定・reboot適用)。
// ---- 前提ピン・速度 (spec §2: 既定 GP4/5・UART1・1Mbps) ----
#define LOG_UART      uart0
#define LOG_BAUD      115200
#define LOG_TX_PIN    0
#define LOG_RX_PIN    1

#define DATA_UART     uart1
#ifndef POC_DATA_BAUD
#define POC_DATA_BAUD 1000000
#endif
#define DATA_TX_PIN   4
#define DATA_RX_PIN   5

#define TIMEOUT_NEUTRAL_MS 200u // spec §8 (直近STATEから200ms無受信で全解放)
#define IMU_GYRO_ZERO_MS 100u // spec §5.13 (IMU 100ms無受信でgyro→0)
#define IMU_STATIC_MS 500u // spec §5.13 (IMU 500ms無受信で静止値へ)

// ---- DMA ring: 16KB (PoC確定) ----
#define RING_BITS 14
#define RING_SIZE (1u << RING_BITS)
static uint8_t dma_ring[RING_SIZE] __attribute__((aligned(RING_SIZE)));

// ---- Core1 -> Core0 inbox (STATE/NEUTRAL以外の受信frame) ----
#define IB_N 8
typedef struct {
    uint8_t type, len, seq;
    uint8_t payload[PROTO_MAX_PAYLOAD];
    uint8_t tr; // 投入路タグ (0=UART・1=CDC。rx_transport_tと同値)
} ib_msg_t;
typedef enum { TR_UART = 0, TR_CDC = 1 } rx_transport_t; // 要求元輸送タグ

// ---- Core1 -> Core0 共有状態 (mutex保護。Core1はpushのみ) ----
typedef struct {
    ctrl_state_t state;   // 最新STATE (u32＋sticks)
    // 最新KEYBOARD (HID keyboard report 8B)。Core1高速路がpush。
    // 有線USBのキーボードIFだけが読む (無線profileでは送出しない)。
    uint8_t kb[8];
    // 受理したKEYBOARD frame数 (診断用。state_framesとは独立)
    uint32_t kb_frames;
    // NEUTRAL受信時にキーボード送出キューを破棄する要求 (Core1→Core0)
    bool kb_clear_req;
    // IMU_SAMPLE (6xint16-LE: ax ay az gx gy gz、Switch出力生値)。Core1高速路が
    // pushし、0x30生成時にCore0が1回だけtakeする (§5.13 report同期)。
    // ringではなく全サンプルを蓄積し、レポート間で合計角度を保存する。
    imu3_pending_t imu_pending;
    uint8_t  last_seq;
    uint8_t  last_type;
    uint8_t  perrcode;    // parser errcode mirror (STATUS用)
    uint32_t frames;
    // 適用したSTATE/NEUTRALの数。timeout-neutral (spec §8) の判定専用。
    // framesはPING/STATUS_REQ等も数えるため、それで延長すると入力源が
    // 止まってもボタンが押されたまま残る。
    uint32_t state_frames;
    uint32_t crc_err;
    uint32_t drop_ev;
    uint32_t iters;
    uint32_t overruns;
    uint32_t boot_code;   // 0=boot中 1=selftest PASS 2=FAIL 3=走行中
    uint32_t boot_detail;
    volatile bool state_accept; // Core0書込・Core1読込 (既定true)
    // baud hunt (B-0) の跨コア信号。全てg_m mutex区間で受渡し。
    volatile bool bt_session;    // Core0書込 (hid open中のみtrue)・Core1読込
    volatile bool baud_locked;   // Core1書込 (2連続有効frameで確定)・Core0読込
    volatile uint8_t baud_idx;   // 現slotの表index (Core1書込・Core0読込)
    volatile bool baud_save_req; // Core1→Core0のBCBR保存要求 (pollがdrain)
    uint8_t baud_save_idx;
    // BAUD_SET (B §3) の跨コア信号。切替実行はCore1 (DMA/UART所有)。
    volatile bool baudx_req;     // Core0→Core1の切替要求 (pollが発行)
    uint8_t baudx_idx;           // 目標index
    volatile bool baudx_reverted; // Core1→Core0の自動復帰報告 (pollがdrain)
    uint8_t baudx_rev_idx;        // 復帰先index
    uint8_t baud_slots[BAUD_N];  // Core0が起動時に組むsweep順 (slot0=last-good)
    uint8_t baud_nslots;
    ib_msg_t ib[IB_N];
    volatile uint8_t ib_w, ib_r;
    uint32_t ib_drop;
} bcon_shared_t;

static mutex_t g_m;
static bcon_shared_t g_s;
static volatile bool g_core1_booted = false;

// ---- USB/BT層への供給 (所有元はCore0。各層は読みのみ) ----
uint8_t bcon_btn[3];
// 最新キーボード状態 (HID report 8B)。poll_tickが共有kbを転記し、
// 有線USBのキーボードIF (usb_wired.c) が変化時のみ送る。
uint8_t bcon_kb[8];
uint16_t bcon_lx = 0x800u, bcon_ly = 0x800u, bcon_rx = 0x800u, bcon_ry = 0x800u;
uint8_t bcon_mac[6]; // 応答順 (初期化で反転済み。BT addrと同一機器)
// 有線USB側の0x40 IMU有効化受信 (usb_wired.cが設定。PLAYER_INFO bit0へOR)。
bool bcon_wired_imu;
// PCからT_IMU_SAMPLEをアクティブに受信中か (500ms無受信の静止ラッチでfalse)。
bool bcon_imu_streaming;

// ---- RUMBLE受信 (BT 0x10復号amp保持。変化時のみRUMBLE frameでPCへ転送) ----
uint32_t bcon_usb_rumble_n;
uint32_t bcon_bt_rumble_n;

// ---- v3セッション (dispatch所有。Core0のみ触る) ----
static v3_session_t g_vs;
static uint8_t g_tx_seq; // Pico->PC 方向SEQ (UART輸送・既存。方向独立・mod256)
static uint8_t g_tx_seq_cdc; // CDC輸送のPico->PC方向SEQ (方向独立・mod256)
static rx_transport_t s_last_rx_transport; // 要求元輸送 (応答の送出先。dual送出禁止)
static link_stats_t s_cst; // CDC parser統計 (UART s_pstと分離。hunt非接触)
static parser_t s_cparser; // Core0-local CDC parser (Core1 s_parserに触らない)
static bool s_cdc_armed; // CDC parser初期化済み
static bool s_cdc_fed; // CDCから1B以上feed済み (輸送切替のresync境界)
static bool s_cdc_idle_gated; // CDC路のidle resync実施済み (無通信1000ms境界)
static uint32_t s_cdc_last_ms; // CDC路の直近parser受理時刻 (resync境界用)
static bool s_wired = true;
static uint8_t s_emulate; // emulate-role (EMUL_ROLE_* in protocol.h)。
                          // TLV永続・再起動適用。既定0=ProCon (personality row 0)。
static uint8_t s_active_emulate; // 起動時に適用した値。再起動待ちの保存値と分離。
static bool s_baud_tx_ok; // hunt確定までUART1 TX抑制 (B-0)。起動時に初期化。
static bool s_baud_was_locked; // re-hunt行の検出用 (起動時に初期化)。
static uint32_t s_boot_baud; // 起動baud (ready表示用。BCBR/sweep解決済み)。
static bool s_neutral_hold; // timeout-neutral中 (STATUS bit2)
static uint32_t s_last_state_ms;
static uint32_t s_last_frames;
static uint32_t s_last_state_frames;
static uint32_t s_last_imu_ms; // IMU直近受信時刻 (§5.13 timeout用)
static uint32_t s_last_imu_frames; // IMU適用数の前回値
static uint32_t s_imu_pending_since_ms; // 最初の未消費サンプル時刻 (late bound)
static bool s_imu_static_latched; // 500ms静止値を適用済み (毎tickの再適用防止)
static uint32_t s_last_kb_frames; // KEYBOARD受理数の前回値 (初回ログ用)
static uint32_t s_rumble_reported; // 前回STATUS時のrumble合計
static bool s_wdt_recovered;
static bool s_bt_init; // BTstack初期化済み (無線起動時のみtrue)
static uint32_t s_reboot_at; // 0以外は指定msでwatchdog reboot (WIRED切替適用)
static uint32_t s_bootsel_at; // 0以外は指定msでreset_usb_boot (開発用BOOTSEL)
static uint32_t s_cdc_rx_frames; // Core0-local CDC受理カウンタ (mutex不要判定用)

// ---- Core0 非ブロッキング UART0 ログリング (毎秒~33ms停止を完全排除) ----
// 起動前 (s_log_async=false) は従来通り同期printf、ループ突入後はリングへ積み
// PL011 TX FIFOの空き分だけ非ブロッキングで排出する。
#define LOG_RING_SIZE 2048u
#define LOG_RING_MASK (LOG_RING_SIZE - 1u)
static char s_u0_ring[LOG_RING_SIZE];
static volatile uint16_t s_u0_r;
static volatile uint16_t s_u0_w;
static uint32_t s_u0_drop;
static bool s_log_async;

static inline void log_uart_drain(void) {
    while (s_u0_r != s_u0_w && uart_is_writable(LOG_UART)) {
        uart_get_hw(LOG_UART)->dr = (uint8_t)s_u0_ring[s_u0_r & LOG_RING_MASK];
        s_u0_r++;
    }
}

static void log_uart_flush_bounded(uint32_t max_ms) {
    uint32_t t0 = time_us_32();
    uint32_t lim_us = max_ms * 1000u;
    while (s_u0_r != s_u0_w && (uint32_t)(time_us_32() - t0) < lim_us) {
        log_uart_drain();
        tight_loop_contents();
    }
}

// ---- Core0 非ブロッキング UART1 TXリング (115200bps/バースト時のCore0停止排除) ----
#define DATA_TX_RING_SIZE 256u
#define DATA_TX_RING_MASK (DATA_TX_RING_SIZE - 1u)
static uint8_t s_u1_ring[DATA_TX_RING_SIZE];
static volatile uint16_t s_u1_r;
static volatile uint16_t s_u1_w;

static inline void data_uart_tx_drain(void) {
    while (s_u1_r != s_u1_w && uart_is_writable(DATA_UART)) {
        uart_get_hw(DATA_UART)->dr = s_u1_ring[s_u1_r & DATA_TX_RING_MASK];
        s_u1_r++;
    }
}

static void data_uart_tx_flush_bounded(uint32_t max_ms) {
    uint32_t t0 = time_us_32();
    uint32_t lim_us = max_ms * 1000u;
    while (s_u1_r != s_u1_w && (uint32_t)(time_us_32() - t0) < lim_us) {
        data_uart_tx_drain();
        tight_loop_contents();
    }
}

// bt_compat.h (probe_line) の実体。通常動作時は非ブロッキングUART0リング＋無線log CDCへ。
void probe_line(const char *s) {
    if (s == NULL) {
        return;
    }
    if (!s_log_async) {
        printf("%s\n", s);
    } else {
        size_t n = strlen(s);
        uint16_t used = (uint16_t)(s_u0_w - s_u0_r);
        if ((uint32_t)used + (uint32_t)n + 2u <= LOG_RING_SIZE) {
            size_t i;
            for (i = 0u; i < n; i++) {
                s_u0_ring[s_u0_w & LOG_RING_MASK] = s[i];
                s_u0_w++;
            }
            s_u0_ring[s_u0_w & LOG_RING_MASK] = '\r';
            s_u0_w++;
            s_u0_ring[s_u0_w & LOG_RING_MASK] = '\n';
            s_u0_w++;
            log_uart_drain();
        } else {
            s_u0_drop++;
        }
    }
    usb_cdc_log_line(s);
}

// ---- Fault可視化 ----
// hid open直後のWDT発火がハングかFault停止かを切り分ける。
// Fault時は積まれたPC/LR等を生UARTへ出す (stdioはIRQ停止時に詰む)。
// 復帰せずぶら下がり、WDTが回収する (wdt=1)。
static void fault_raw_putc(char c)
{
    while (!uart_is_writable(LOG_UART)) {
    }
    uart_putc_raw(LOG_UART, (uint8_t)c);
}

static void fault_raw_hex(uint32_t v)
{
    int k;
    for (k = 28; k >= 0; k -= 4) {
        uint32_t n = (v >> (uint32_t)k) & 0xFu;
        fault_raw_putc((char)(n < 10u ? (uint32_t)'0' + n : (uint32_t)'a' + (n - 10u)));
    }
}

static void fault_raw_str(const char *s)
{
    while (*s != '\0') {
        fault_raw_putc(*s++);
    }
}

/* EXC_RETURN(bit2)でMSP/PSPを選び、CFSR/HFSR/MMFAR/BFARを出す。
 * snprintf/printfは使わない (溢れスタック上での再フォルト回避)。 */
__attribute__((used)) static void fault_entry_ex(uint32_t excret, uint32_t *sp)
{
    /* sp: r0 r1 r2 r3 r12 lr pc psr */
    fault_raw_str("FAULT lr=");
    fault_raw_hex(excret);
    fault_raw_str(" pc=");
    fault_raw_hex(sp[6]);
    fault_raw_str(" slr=");
    fault_raw_hex(sp[5]);
    fault_raw_str(" cfsr=");
    fault_raw_hex(*((volatile uint32_t *)0xE000ED28u));
    fault_raw_str(" hfsr=");
    fault_raw_hex(*((volatile uint32_t *)0xE000ED2Cu));
    fault_raw_str(" mmfar=");
    fault_raw_hex(*((volatile uint32_t *)0xE000ED34u));
    fault_raw_str(" bfar=");
    fault_raw_hex(*((volatile uint32_t *)0xE000ED38u));
    fault_raw_putc('\n');
    while (1) {
        tight_loop_contents();
    }
}

/* SDKのベクタはHardFault_Handlerを見ない (isr_invalid無言停止) ため、
 * exception_set_exclusive_handlerで掛けるのが正規手段。
 * C関数化するとプロローグpushでSPがずれ積みフレームを外すためnaked必須。 */
__attribute__((naked)) static void hardfault_reporter(void)
{
    __asm volatile (
        "mrs r1, msp\n"   /* r1 = sp候補 */
        "mov r0, lr\n"    /* r0 = EXC_RETURN */
        "tst r0, #4\n"    /* bit2: 0=MSP, 1=PSP */
        "beq 1f\n"
        "mrs r1, psp\n"
        "1: b fault_entry_ex\n" /* tail-call (r0=excret, r1=sp)。pushなし */
    );
}

/* スタックガード (MSPLIM)。
 * SDK既定では無効 (PICO_USE_STACK_GUARDS=0) のため手で入れる。
 * 溢れの無言破壊をSTKOF確定Fault化する。Core0/Core1それぞれの自コアで呼ぶ。 */
extern uint32_t __StackBottom;
extern uint32_t __StackOneBottom;
static void stack_guard_install(uint32_t *bottom)
{
    __asm volatile ("msr msplim, %0" :: "r" (bottom));
}

// ---------------- Core1: parser callback (mutex pushのみ) ----------------

// ---------------- Core1: parser callback (mutex pushのみ) ----------------
static link_stats_t s_pst;
static parser_t s_parser;

// ---- baud hunt (B-0) のCore1側状態。非ブロッキング遷移のみ (WDT安全) ----
#define HUNT_DWELL_MS 150u // spec §1: 各slot 150ms試聴
#define BREAK_LOW_US 20000u // re-hunt要求BREAKの判定閾値 (20ms)
typedef struct {
    uint8_t slots[BAUD_N];
    uint8_t nslots;
    uint8_t at;
    uint32_t dwell_until;
    baud_lock_t lock;
    uint16_t err_base;  // gap検出用 (err_crc baseline)
    uint16_t drop_base; // gap検出用 (err_drop baseline)
    bool locked;
    bool armed; // selftest合成frameをlock計数から外す錠 (init後にtrue)
    uint32_t brk_low_since_us; // RX-low継続の起点 (BREAK検出用、time_us_32)
    bool brk_fired;            // 現low-episodeで発火済み (再発火防止)
} hunt_t;
static hunt_t s_hunt;

// ---- BAUD_SET (B §3) のCore1側状態。切替実行はCore1 (DMA/UART所有)。
// Core0は要求 (baudx_req) の発行と保存drainのみ。
static baudx_t s_baudx;

// ---- SEQ再同期 (spec §3)。Core1専用・無錠 ----
// PCは接続ごとにSEQを0から振り直す。無通信がこの時間続いたら次の接続とみなし、
// 欠番判定の基準を捨てる (起動時の偽ERR_SEQ_GAP対策)。200msの中立解放より
// 長く取り、セッション内の短い途切れでは欠番検出を残す。
#define SEQ_RESYNC_IDLE_MS 1000u
#define SEQ_RESYNC_IDLE_US 1000000u
static uint32_t s_rx_last_us; // 直近の有効frame受理時刻 (time_us_32)
static bool s_rx_seen;        // 前回の再同期以降に有効frameを受理したか

// g_m保持中に呼ぶ。IMU_SAMPLE LEN=12 を6xint16へ展開し、0x30生成時に
// 1回だけ消費されるreport同期バッファへ積む (§5.13)。
static inline void imu_apply_locked(const uint8_t *p) {
    int16_t sample[IMU3_AXES];
    int k;
    for (k = 0; k < IMU3_AXES; k++) {
        sample[k] = (int16_t)(p[k * 2] | ((uint16_t)p[k * 2 + 1] << 8));
    }
    imu3_push(&g_s.imu_pending, sample);
}

// g_m保持中に呼ぶ。hunt確定/BREAK時のUART路inbox掃除 (CDC路温存)。
// noinlineにしてbcon_frame_cbの毎フレーム288Bスタック確保を防ぐ。
static __attribute__((noinline)) void purge_uart_inbox_locked(bool enqueue_status_req) {
    ib_msg_t keep[IB_N];
    uint8_t rr = g_s.ib_r, ww = g_s.ib_w, n = 0u, k;
    while (rr != ww) {
        if (g_s.ib[rr].tr == (uint8_t)TR_CDC) {
            keep[n] = g_s.ib[rr];
            n++;
        }
        rr = (uint8_t)((rr + 1u) % IB_N);
    }
    for (k = 0u; k < n; k++) {
        g_s.ib[k] = keep[k];
    }
    g_s.ib_r = 0u;
    g_s.ib_w = n;
    if (enqueue_status_req && (uint8_t)((n + 1u) % IB_N) != g_s.ib_r) {
        ib_msg_t *m = &g_s.ib[n];
        m->type = T_STATUS_REQ;
        m->len = 0u;
        m->seq = 0u;
        m->tr = (uint8_t)TR_UART;
        g_s.ib_w = (uint8_t)((n + 1u) % IB_N);
    }
}

static void __not_in_flash_func(bcon_frame_cb)(uint8_t type, const uint8_t *p,
                                               uint8_t len, uint8_t seq,
                                               void *user) {
    (void)user;
    s_rx_last_us = time_us_32();
    s_rx_seen = true;
    mutex_enter_blocking(&g_m);
    if (!g_s.baud_locked && s_hunt.armed) {
        // hunt中 (B-0): 有効frame 2連続で確定。確定前のinboxは未確定baudの
        // 産物のため捨てる (selftest直後のpurgeと同義)。
        if (baud_lock_feed(&s_hunt.lock, true)) {
            purge_uart_inbox_locked(true);
            g_s.baud_locked = true;
            g_s.baud_idx = s_hunt.slots[s_hunt.at];
            g_s.baud_save_req = true;
            g_s.baud_save_idx = g_s.baud_idx;
            s_hunt.locked = true;
        }
    }
    bool trusted = g_s.baud_locked;
    if (s_baudx.phase == BAUDX_MOVED && s_baudx.adopt_n < 2u) {
        // BAUD_SET確定待ち: 新rateの連続有効frameを数える (B §3の初回を
        // 2連続に硬化。単発fluke保存の防止。分断はloop側が割る)。
        s_baudx.adopt_n++;
        if (s_baudx.adopt_n >= 2u) {
            g_s.baud_save_req = true; // 確定保存 (Core0がdrain)
            g_s.baud_save_idx = s_baudx.cur;
        }
    }
    if (type == T_STATE && proto_state_len_ok(len)) {
        if (trusted && g_s.state_accept) {
            g_s.state.buttons =
                (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
            if (len == 8) {
                g_s.state.lx = (uint16_t)p[4] << 4;
                g_s.state.ly = (uint16_t)p[5] << 4;
                g_s.state.rx = (uint16_t)p[6] << 4;
                g_s.state.ry = (uint16_t)p[7] << 4;
            } else { /* LEN=12: u16LE pairs, masked to 12 bits */
                g_s.state.lx = (uint16_t)(p[4] | ((uint16_t)p[5] << 8)) & 0x0FFFu;
                g_s.state.ly = (uint16_t)(p[6] | ((uint16_t)p[7] << 8)) & 0x0FFFu;
                g_s.state.rx = (uint16_t)(p[8] | ((uint16_t)p[9] << 8)) & 0x0FFFu;
                g_s.state.ry = (uint16_t)(p[10] | ((uint16_t)p[11] << 8)) & 0x0FFFu;
            }
            __atomic_store_n(&g_s.state_frames, g_s.state_frames + 1u, __ATOMIC_RELEASE);
        }
    } else if (type == T_IMU_SAMPLE && len == 12) {
        // IMU生値 (§5.13)。STATEと同trust (確定baud＋state_accept)。
        // LEN12のみ受理し、report同期バッファへ積む。0x30生成時に1回だけtakeする。
        if (trusted && g_s.state_accept && p != NULL) {
            imu_apply_locked(p);
        }
    } else if (type == T_KEYBOARD && len == 8u) {
        // HID keyboard full state (§5.14)。STATEと同じtrust。
        // [0]=modifiers [1]=consumer予約 [2..7]=keycodes。予約は常に0を送る。
        if (trusted && g_s.state_accept && p != NULL) {
            memcpy(g_s.kb, p, sizeof(g_s.kb));
            g_s.kb[1] = 0u;
            __atomic_store_n(&g_s.kb_frames, g_s.kb_frames + 1u, __ATOMIC_RELEASE);
        }
    } else if (type == T_NEUTRAL && len == 0) {
        // 安全停止はUNSUPPORTED下でも適用する (dispatchと同義)。
        // ただしhunt確定前は未確定baudのため適用しない。
        if (trusted) {
            g_s.state.buttons = 0u;
            g_s.state.lx = g_s.state.ly = 0x800u;
            g_s.state.rx = g_s.state.ry = 0x800u;
            memset(g_s.kb, 0, sizeof(g_s.kb));
            g_s.kb_clear_req = true;
            __atomic_store_n(&g_s.state_frames, g_s.state_frames + 1u, __ATOMIC_RELEASE);
        }
    } else {
        // CONFIG/HELLO/PING等は inbox へ。Core0がdispatchする
        // (Flash書込を伴うためCore1では実行しない)。
        uint8_t nw = (uint8_t)((g_s.ib_w + 1u) % IB_N);
        if (nw == g_s.ib_r) {
            g_s.ib_drop++;
        } else {
            ib_msg_t *m = &g_s.ib[g_s.ib_w];
            m->type = type;
            m->len = (len > PROTO_MAX_PAYLOAD) ? PROTO_MAX_PAYLOAD : len;
            m->seq = seq;
            m->tr = (uint8_t)TR_UART; // UART路投入
            if (p != NULL && m->len > 0) memcpy(m->payload, p, m->len);
            __atomic_store_n(&g_s.ib_w, nw, __ATOMIC_RELEASE);
        }
    }
    g_s.last_seq = seq;
    g_s.last_type = type;
    g_s.crc_err = s_pst.err_crc;
    g_s.drop_ev = s_pst.err_drop;
    g_s.perrcode = s_pst.errcode;
    __atomic_store_n(&g_s.frames, g_s.frames + 1u, __ATOMIC_RELEASE);
    mutex_exit(&g_m);
    __sev();
}

// ---------------- Core0: CDC parser callback (Core0-local・mutex pushのみ) ----------------
// Core1のs_parser/s_pst・DMA路・hunt/BAUD_SETには一切触らない。UART hunt
// (s_hunt/s_baudx/store_baud) とは無関係で、trusted条件はCDC connectedのみ。
// Core1 bcon_frame_cbと異なりbaud lock計数・adopt計数は行わない。
// 呼出はCore0のpoll_tick内parser_feed_bufからのみ。g_m非保持で呼ぶこと
// (cb内でenterするため。保持したままfeedすると自己deadlock)。
static void cdc_frame_cb(uint8_t type, const uint8_t *p, uint8_t len,
                         uint8_t seq, void *user) {
    (void)user;
    mutex_enter_blocking(&g_m);
    if (type == T_STATE && proto_state_len_ok(len)) {
        if (g_s.state_accept) {
            g_s.state.buttons =
                (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
            if (len == 8) {
                g_s.state.lx = (uint16_t)p[4] << 4;
                g_s.state.ly = (uint16_t)p[5] << 4;
                g_s.state.rx = (uint16_t)p[6] << 4;
                g_s.state.ry = (uint16_t)p[7] << 4;
            } else { /* LEN=12: u16LE pairs, masked to 12 bits */
                g_s.state.lx = (uint16_t)(p[4] | ((uint16_t)p[5] << 8)) & 0x0FFFu;
                g_s.state.ly = (uint16_t)(p[6] | ((uint16_t)p[7] << 8)) & 0x0FFFu;
                g_s.state.rx = (uint16_t)(p[8] | ((uint16_t)p[9] << 8)) & 0x0FFFu;
                g_s.state.ry = (uint16_t)(p[10] | ((uint16_t)p[11] << 8)) & 0x0FFFu;
            }
            __atomic_store_n(&g_s.state_frames, g_s.state_frames + 1u, __ATOMIC_RELEASE);
        }
    } else if (type == T_IMU_SAMPLE && len == 12) {
        // IMU生値 (§5.13)。UART路と同形 (CDC路はstate_acceptのみ見る)。
        if (g_s.state_accept && p != NULL) {
            imu_apply_locked(p);
        }
    } else if (type == T_KEYBOARD && len == 8u) {
        // HID keyboard full state (§5.14)。CDC路もUART路と同形。
        if (g_s.state_accept && p != NULL) {
            memcpy(g_s.kb, p, sizeof(g_s.kb));
            g_s.kb[1] = 0u;
            __atomic_store_n(&g_s.kb_frames, g_s.kb_frames + 1u, __ATOMIC_RELEASE);
        }
    } else if (type == T_NEUTRAL && len == 0) {
        g_s.state.buttons = 0u;
        g_s.state.lx = g_s.state.ly = 0x800u;
        g_s.state.rx = g_s.state.ry = 0x800u;
        memset(g_s.kb, 0, sizeof(g_s.kb));
        g_s.kb_clear_req = true;
        __atomic_store_n(&g_s.state_frames, g_s.state_frames + 1u, __ATOMIC_RELEASE);
    } else {
        // CONFIG/HELLO/PING等は既存inboxへ。溢れはib_drop (UART路と同一)。
        uint8_t nw = (uint8_t)((g_s.ib_w + 1u) % IB_N);
        if (nw == g_s.ib_r) {
            g_s.ib_drop++;
        } else {
            ib_msg_t *m = &g_s.ib[g_s.ib_w];
            m->type = type;
            m->len = (len > PROTO_MAX_PAYLOAD) ? PROTO_MAX_PAYLOAD : len;
            m->seq = seq;
            m->tr = (uint8_t)TR_CDC; // CDC路投入
            if (p != NULL && m->len > 0) memcpy(m->payload, p, m->len);
            __atomic_store_n(&g_s.ib_w, nw, __ATOMIC_RELEASE);
        }
    }
    g_s.last_seq = seq;
    g_s.last_type = type;
    g_s.crc_err = s_cst.err_crc;
    g_s.drop_ev = s_cst.err_drop;
    g_s.perrcode = s_cst.errcode;
    __atomic_store_n(&g_s.frames, g_s.frames + 1u, __ATOMIC_RELEASE);
    mutex_exit(&g_m);
    s_cdc_rx_frames++;
}

#if POKECON_INPUT
// PokeCon mode: line buffer -> pokecon_parse_line() -> g_s.state.
// Applies under the same trust rules as the v3 fast path (STATE needs
// state_accept, END/NEUTRAL always, malformed counted like err_crc).
// Frames advance so the 200ms timeout-neutral path keeps working.
static pokecon_linebuf_t s_pokelb;

static void pokecon_drain_byte(uint8_t b) {
    ctrl_state_t ns = {0};
    pokecon_rc_t rc = POKE_IGNORE;
    bool done;
    if (b != (uint8_t)'\n' && b != (uint8_t)'\r') {
        /* 改行以外はバッファ格納のみでmutex不要 (1B毎のロック競合を排除)。 */
        done = pokecon_linebuf_feed(&s_pokelb, (char)b, &ns, &rc);
        if (!done) {
            return;
        }
        mutex_enter_blocking(&g_m);
        if (g_s.crc_err < 0xFFFFu) {
            g_s.crc_err++;
        }
        __atomic_store_n(&g_s.frames, g_s.frames + 1u, __ATOMIC_RELEASE);
        mutex_exit(&g_m);
        __sev();
        return;
    }
    mutex_enter_blocking(&g_m);
    ns = g_s.state;
    done = pokecon_linebuf_feed(&s_pokelb, (char)b, &ns, &rc);
    if (done) {
        if (rc == POKE_OK) {
            if (g_s.baud_locked && g_s.state_accept) {
                g_s.state = ns;
                __atomic_store_n(&g_s.state_frames, g_s.state_frames + 1u, __ATOMIC_RELEASE);
            }
        } else if (rc == POKE_END) {
            if (g_s.baud_locked) {
                g_s.state = ns;
                __atomic_store_n(&g_s.state_frames, g_s.state_frames + 1u, __ATOMIC_RELEASE);
            }
        } else {
            if (g_s.crc_err < 0xFFFFu) {
                g_s.crc_err++;
            }
        }
        if (rc != POKE_IGNORE) {
            g_s.last_type = (rc == POKE_END) ? T_NEUTRAL : T_STATE;
            __atomic_store_n(&g_s.frames, g_s.frames + 1u, __ATOMIC_RELEASE);
        }
    }
    mutex_exit(&g_m);
    if (done && rc != POKE_IGNORE) {
        __sev();
    }
}
#endif

static uint32_t core1_selftest(void) {
#if POKECON_INPUT
    {
        size_t k;
        const char *a = "10 08\r\n"; // A press, sticks held
        const char *e = "end\r\n";   // full neutral
        pokecon_linebuf_init(&s_pokelb);
        for (k = 0u; a[k] != '\0'; k++) {
            pokecon_drain_byte((uint8_t)a[k]);
        }
        if (g_s.state.buttons != BTN_A) return 0x10;
        if (g_s.state.lx != 0x800u) return 0x20;
        if (g_s.frames != 1u) return 0x30;
        for (k = 0u; e[k] != '\0'; k++) {
            pokecon_drain_byte((uint8_t)e[k]);
        }
        if (g_s.state.buttons != 0u || g_s.state.lx != 0x800u) return 0x40;
        if (g_s.frames != 2u) return 0x50;
        if (g_s.last_type != T_NEUTRAL) return 0x60;
        if (g_s.ib_w != 0u) return 0x70;
        return 0;
    }
#else
    uint8_t f[64];
    uint8_t pl[8];
    pl[0] = (uint8_t)(BTN_A & 0xFFu);
    pl[1] = (uint8_t)((BTN_A >> 8) & 0xFFu);
    pl[2] = 0; pl[3] = 0;
    pl[4] = pl[5] = pl[6] = pl[7] = 0x80;
    size_t n;
    n = frame_build(f, T_STATE, pl, 8, 0x10);
    parser_feed_buf(&s_parser, f, n);
    n = frame_build(f, T_NEUTRAL, NULL, 0, 0x11);
    parser_feed_buf(&s_parser, f, n);
    n = frame_build(f, T_PING, NULL, 0, 0x12);
    parser_feed_buf(&s_parser, f, n);
    if (g_s.frames != 3) return 0x10 + g_s.frames;
    if (s_pst.err_crc != 0 || s_pst.err_drop != 0) return 0x20;
    if (g_s.last_type != T_PING || g_s.last_seq != 0x12) return 0x30;
    if (g_s.state.buttons != 0u || g_s.state.lx != 0x800u) return 0x40;
    // PINGはinboxに届いている事 (STATE/NEUTRALはlive適用のためinbox外)。
    if (g_s.ib_w != 1u) return 0x50;
    return 0;
#endif
}

static int g_dma_ch = -1;
static uint32_t g_rd = 0;

// BREAK受信 (re-hunt要求): lock解除→sweep再開 (slot0=現rate)。
// 通常trafficはstop bitで必ずhighに戻るため、20ms以上のlowは
// 明示操作以外にあり得ない。UART非依存のためどのbaudでも検出できる。
// inboxは旧rateの産物のため捨てる。TXはCore0 pollが閉じる。
static void hunt_on_break(uint32_t now) {
    uint8_t order[BAUD_N];
    uint8_t n;
    uint8_t cur;
    uint8_t k;
    mutex_enter_blocking(&g_m);
    cur = g_s.baud_idx;
    mutex_exit(&g_m);
    if (!baud_idx_valid(cur)) {
        cur = 0u;
    }
    n = baud_sweep_order(cur, (uint32_t)POC_DATA_BAUD, order);
    if (n == 0u) {
        order[0] = 0u;
        n = 1u;
    }
    for (k = 0u; k < n; k++) {
        s_hunt.slots[k] = order[k];
    }
    s_hunt.nslots = n;
    s_hunt.at = 0u; // UARTは既にorder[0]=cur。切替不要、dwellのみ更新。
    s_hunt.locked = false;
    baud_lock_reset(&s_hunt.lock);
    s_hunt.err_base = s_pst.err_crc;
    s_hunt.drop_base = s_pst.err_drop;
    s_hunt.dwell_until = now + HUNT_DWELL_MS;
    s_baudx.phase = BAUDX_IDLE; // BAUD_SET途上なら破棄 (BREAK優先)
    s_baudx.adopt_n = 0u;
    mutex_enter_blocking(&g_m);
    g_s.baud_locked = false;
    g_s.baud_idx = order[0];
    g_s.baud_save_req = false; // 旧要求は無効
    purge_uart_inbox_locked(false);
    mutex_exit(&g_m);
}

// UART1のbaud切替のHW部 (DMA停止→drain→set_baudrate→parser再init
// (acc捨て・stats保持)→ring再同期→DMA再開)。hunt/BAUD_SETの共有下請け。
// Core1専用 (DMA/UARTはCore1所有)。
static void baud_hw_switch(uint32_t bps) {
    dma_channel_abort(g_dma_ch); // 停止＋無効化 (再開はset_write_addr trig)
    while (uart_is_readable(DATA_UART)) {
        (void)uart_getc(DATA_UART);
    }
    // RP2350: UARTRSR/UARTECRは同一アドレス。rsrへの書込でclear。
    uart_get_hw(DATA_UART)->rsr = 0xFF;
    (void)uart_set_baudrate(DATA_UART, bps);
    parser_init(&s_parser, bcon_frame_cb, NULL, &s_pst); // acc捨て・stats保持
    // DMAはring先頭から書き直すので読み位置も先頭へ。旧write位置に合わせると
    // 次の読みが ring[旧位置..末尾] の過去frame (正CRC) を再生し、hunt が
    // 誰も使っていない slot で偽lock→BCBR保存→ホストから無応答になる。
    g_rd = 0u;
    dma_channel_set_write_addr(g_dma_ch, dma_ring, true);
}

// slot切替: 上記HW部＋hunt bookkeeping (2-frame計数reset等)。
static void hunt_set_slot(uint8_t at, uint32_t now) {
    uint32_t bps = baud_bps(s_hunt.slots[at]);
    if (bps == 0u) {
        return;
    }
    baud_hw_switch(bps);
    baud_lock_reset(&s_hunt.lock);
    s_hunt.err_base = s_pst.err_crc;
    s_hunt.drop_base = s_pst.err_drop;
    s_hunt.at = at;
    s_hunt.dwell_until = now + HUNT_DWELL_MS;
    mutex_enter_blocking(&g_m);
    g_s.baud_idx = s_hunt.slots[at];
    mutex_exit(&g_m);
}

// BAUD_SET切替の実行部 (HW切替＋正本・mirror更新)。
static void baudx_do_switch(uint8_t idx) {
    uint32_t bps = baud_bps(idx);
    if (bps == 0u) {
        return;
    }
    baud_hw_switch(bps);
    s_baudx.cur = idx;
    s_baudx.err_base = s_pst.err_crc;
    s_baudx.drop_base = s_pst.err_drop;
    mutex_enter_blocking(&g_m);
    g_s.baud_idx = idx;
    mutex_exit(&g_m);
}

// Core1 ホットループ (SRAM常駐・XIPストールゼロ・定常時mutexゼロ)。
static void __not_in_flash_func(core1_run_loop)(void) {
    uint32_t iters = 0u;
    uint32_t ovr = 0u;
    uint32_t last_stat_us = time_us_32();
    s_hunt.brk_low_since_us = last_stat_us;

    for (;;) {
        uint32_t wa = dma_hw->ch[g_dma_ch].write_addr;
        uint32_t idx = (wa - (uint32_t)dma_ring) & (RING_SIZE - 1u);
        if (idx != g_rd) {
#if POKECON_INPUT
            {
                uint32_t p = g_rd;
                while (p != idx) {
                    pokecon_drain_byte(dma_ring[p]);
                    p = (p + 1u) & (RING_SIZE - 1u);
                }
            }
#else
            if (idx > g_rd) {
                parser_feed_buf(&s_parser, &dma_ring[g_rd], idx - g_rd);
            } else {
                parser_feed_buf(&s_parser, &dma_ring[g_rd], RING_SIZE - g_rd);
                if (idx > 0u) parser_feed_buf(&s_parser, &dma_ring[0], idx);
            }
#endif
            g_rd = idx;
        }
        if (uart_get_hw(DATA_UART)->rsr & UART_UARTRSR_OE_BITS) {
            // RP2350: UARTRSR/UARTECRは同一アドレス。rsrへの書込でclear。
            uart_get_hw(DATA_UART)->rsr = 0xFF;
            ovr++;
        }
        iters++;
        if ((iters & 0x3FFu) == 0u) {
            uint32_t now_us = time_us_32();
            bool need_ms = (!s_hunt.locked || s_baudx.phase != BAUDX_IDLE);
            bool req = __atomic_load_n(&g_s.baudx_req, __ATOMIC_ACQUIRE);
            // BREAK検出 (re-hunt要求)。time_us_32で除算ゼロ。
            bool brk_fire = false;
            if (gpio_get(DATA_RX_PIN)) {
                s_hunt.brk_low_since_us = now_us;
                s_hunt.brk_fired = false;
            } else if (!s_hunt.brk_fired &&
                       (uint32_t)(now_us - s_hunt.brk_low_since_us) >= BREAK_LOW_US) {
                s_hunt.brk_fired = true;
                brk_fire = true;
                need_ms = true;
            }
            if (s_rx_seen && (uint32_t)(now_us - s_rx_last_us) >= SEQ_RESYNC_IDLE_US) {
                link_stats_seq_resync(&s_pst);
                s_rx_seen = false;
            }
            if (need_ms || req) {
                uint32_t now_ms = to_ms_since_boot(get_absolute_time());
                if (brk_fire) {
                    hunt_on_break(now_ms);
                }
                if (!s_hunt.locked) {
                    if ((int32_t)(now_ms - s_hunt.dwell_until) >= 0) {
                        hunt_set_slot((uint8_t)((s_hunt.at + 1u) % s_hunt.nslots),
                                      now_ms);
                    } else if (s_pst.err_crc != s_hunt.err_base ||
                               s_pst.err_drop != s_hunt.drop_base) {
                        s_hunt.err_base = s_pst.err_crc;
                        s_hunt.drop_base = s_pst.err_drop;
                        baud_lock_feed(&s_hunt.lock, false);
                    }
                }
                if (req) {
                    uint8_t ridx = 0u, actual = 0u;
                    bool got_req = false;
                    mutex_enter_blocking(&g_m);
                    if (g_s.baudx_req) {
                        actual = g_s.baud_idx;
                        g_s.baudx_req = false;
                        got_req = true;
                        ridx = g_s.baudx_idx;
                    }
                    mutex_exit(&g_m);
                    if (got_req) {
                        (void)baud_change_request(&s_baudx, actual, ridx, now_ms);
                    }
                }
                if (s_baudx.phase == BAUDX_ARMED &&
                    (int32_t)(now_ms - s_baudx.at) >= 0) {
                    baudx_do_switch(s_baudx.target);
                    s_baudx.phase = BAUDX_MOVED;
                    s_baudx.revert_at = now_ms + BAUDX_REVERT_MS;
                    s_baudx.adopt_n = 0u;
                } else if (s_baudx.phase == BAUDX_MOVED) {
                    if (s_baudx.adopt_n >= 2u) {
                        s_baudx.phase = BAUDX_IDLE;
                    } else {
                        if (s_pst.err_crc != s_baudx.err_base ||
                            s_pst.err_drop != s_baudx.drop_base) {
                            s_baudx.err_base = s_pst.err_crc;
                            s_baudx.drop_base = s_pst.err_drop;
                            s_baudx.adopt_n = 0u;
                        }
                        if ((int32_t)(now_ms - s_baudx.revert_at) >= 0) {
                            baudx_do_switch(s_baudx.prev);
                            s_baudx.phase = BAUDX_IDLE;
                            mutex_enter_blocking(&g_m);
                            g_s.baudx_reverted = true;
                            g_s.baudx_rev_idx = s_baudx.cur;
                            mutex_exit(&g_m);
                        }
                    }
                }
            }
            if ((uint32_t)(now_us - last_stat_us) >= 50000u) {
                last_stat_us = now_us;
                mutex_enter_blocking(&g_m);
                g_s.iters = iters;
                g_s.overruns = ovr;
                g_s.crc_err = s_pst.err_crc;
                g_s.drop_ev = s_pst.err_drop;
                g_s.last_seq = s_pst.last_seq;
                g_s.perrcode = s_pst.errcode;
                mutex_exit(&g_m);
            }
        }
    }
}

static void core1_entry(void) {
    stack_guard_install(&__StackOneBottom); // MSPLIMガード
    // PoC確定: lockout victim初期化 (flash_safe_executeの相手側)。
    bool ok_init = flash_safe_execute_core_init();
    (void)ok_init;

    memset(&s_pst, 0, sizeof(s_pst));
    parser_init(&s_parser, bcon_frame_cb, NULL, &s_pst);
    g_s.state.lx = g_s.state.ly = 0x800u;
    g_s.state.rx = g_s.state.ry = 0x800u;
    g_s.state_accept = true;
#if POKECON_INPUT
    g_s.baud_locked = true; // 固定rateのため先頭byteからtrustする
#endif

    uint32_t st = core1_selftest();
    // selftestの合成SEQ(0x12)を基準に残すと、PCの初回frameが必ず欠番になる。
    link_stats_seq_resync(&s_pst);
    s_rx_seen = false;
    mutex_enter_blocking(&g_m);
    g_s.boot_code = (st == 0) ? 1u : 2u;
    g_s.boot_detail = st;
    // selftestのinbox残渣を捨てる (起動時1回のみ)。
    g_s.ib_r = g_s.ib_w;
    mutex_exit(&g_m);

    // hunt init (B-0): slotsはCore0がBCBR込で組済み。armedはselftest後に
    // 立てる (合成3 frameをlock計数に入れない)。
    {
        uint8_t k;
        mutex_enter_blocking(&g_m);
        s_hunt.nslots = g_s.baud_nslots;
        if (s_hunt.nslots == 0u || s_hunt.nslots > BAUD_N) {
            s_hunt.nslots = 1u;
            s_hunt.slots[0] = 0u;
        } else {
            for (k = 0u; k < s_hunt.nslots; k++) {
                s_hunt.slots[k] = g_s.baud_slots[k];
            }
        }
        s_hunt.at = 0u;
        s_hunt.locked = g_s.baud_locked; // 単slot構成は確定済みで起動
        s_baudx.cur = g_s.baud_idx;      // BAUD_SET正本の初期値
        s_baudx.phase = BAUDX_IDLE;
        s_baudx.adopt_n = 0u;
#if POKECON_INPUT
        // PokeCon modeは固定rate (derated 115200 buildと組。spec §2)。
        // hunt sweepなし・即lockでTXを開ける (B-0 bypass。自動判別なし)。
        s_hunt.nslots = 1u;
        s_hunt.slots[0] = g_s.baud_idx;
        s_hunt.locked = true;
        g_s.baud_locked = true;
#endif
        mutex_exit(&g_m);
        baud_lock_reset(&s_hunt.lock);
        s_hunt.err_base = s_pst.err_crc;
        s_hunt.drop_base = s_pst.err_drop;
        s_hunt.dwell_until = to_ms_since_boot(get_absolute_time()) +
            HUNT_DWELL_MS;
        s_hunt.armed = true;
    }

    uint32_t boot_bps = baud_bps(g_s.baud_idx);
    if (boot_bps == 0u) {
        boot_bps = POC_DATA_BAUD;
    }
    uart_init(DATA_UART, boot_bps);
    gpio_set_function(DATA_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(DATA_RX_PIN, GPIO_FUNC_UART);
    gpio_pull_up(DATA_RX_PIN); // フロート時の誤BREAK防止＋ノイズ耐性
    uart_set_hw_flow(DATA_UART, false, false);
    uart_set_format(DATA_UART, 8, 1, UART_PARITY_NONE);
    uart_set_fifo_enabled(DATA_UART, true);
    while (uart_is_readable(DATA_UART)) (void)uart_getc(DATA_UART);

    g_dma_ch = dma_claim_unused_channel(true);
    dma_channel_config c = dma_channel_get_default_config(g_dma_ch);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
    channel_config_set_read_increment(&c, false);
    channel_config_set_write_increment(&c, true);
    channel_config_set_ring(&c, true, RING_BITS);
    channel_config_set_dreq(&c, DREQ_UART1_RX);
    dma_channel_configure(g_dma_ch, &c, dma_ring, &uart_get_hw(DATA_UART)->dr,
                          0xFFFFFFFFu, true);

    mutex_enter_blocking(&g_m);
    if (g_s.boot_code == 1) g_s.boot_code = 3u;
    mutex_exit(&g_m);
    g_core1_booted = true;

    core1_run_loop();
}

// ---------------- Core0: UART1 TX (Pico->PC。非ブロッキングリング＋FIFO即排出) ----------------
// UART専用gate (baud_locked)。CDC TXはcdc_tx_frameの独立gateを使う。
static void uart_tx_frame(uint8_t type, const uint8_t *payload, uint8_t len) {
    uint8_t out[PROTO_FRAME_MAX];
    size_t n;
    uint16_t used;
    if (!s_baud_tx_ok) {
        return; // hunt中TX抑制 (B-0)。確定後に開放する。
    }
    n = frame_build(out, type, payload, len, g_tx_seq);
    if (n == 0u) {
        return;
    }
    data_uart_tx_drain();
    used = (uint16_t)(s_u1_w - s_u1_r);
    if ((uint32_t)used + (uint32_t)n > DATA_TX_RING_SIZE) {
        return; // 背圧時はブロックせず破棄 (WDT安全)
    }
    for (size_t i = 0u; i < n; i++) {
        s_u1_ring[s_u1_w & DATA_TX_RING_MASK] = out[i];
        s_u1_w++;
    }
    g_tx_seq++;
    data_uart_tx_drain();
}

// ---------------- Core0: CDC TX (Pico->PC。UART huntとは無関係) ----------------
// 独立gate: tud_cdc connected + write_available。s_baud_tx_okは見ない。
// nonblock: 積めない分は捨てる (次tickの周期STATUSで取り返す。RUMBLE/
// PLAYER_INFOはsent更新済みのため再queueされない。PONG/HELLO_ACK等の
// 単発応答は落とす。CDCはhuntなしで単発実行のためretry不要だがhostが
// 繰返すことは許す)。
static void cdc_tx_frame(uint8_t type, const uint8_t *payload, uint8_t len) {
    uint8_t out[PROTO_FRAME_MAX];
    size_t n;
    uint32_t avail, put;
    if (!usb_cdc_connected()) {
        return;
    }
    n = frame_build(out, type, payload, len, g_tx_seq_cdc);
    if (n == 0) {
        return;
    }
    avail = usb_cdc_write_available();
    if (avail < n) {
        return; // 背圧時は捨てる (blockしない。WDT安全)
    }
    put = usb_cdc_write_bytes(out, (uint32_t)n);
    if (put == n) {
        g_tx_seq_cdc++;
        usb_cdc_write_flush();
    }
}

// 輸送別TX: 要求元輸送へだけ送る (dual送出禁止)。
static void tx_frame(uint8_t type, const uint8_t *payload, uint8_t len) {
    if (s_last_rx_transport == TR_CDC) {
        cdc_tx_frame(type, payload, len);
    } else {
        uart_tx_frame(type, payload, len);
    }
}

// ---------------- Core0: STATUS組立 (新鮮なHW状態で作る) ----------------
// Core0のスタックは2KB。stats_print (自動STATUS) から呼ばれるため、共有状態の
// 丸ごと複写 (inbox込み) は避け、要る項目だけ写す。丸ごと複写していた版は
// stats_print 1248B＋本関数 520B で溢れ、MSPLIM Fault→2秒後WDTになっていた。
static void send_status(void) {
    uint8_t flags = 0u;
    uint8_t payload[7];
    uint8_t last_seq, perrcode;
    uint32_t crc_err, drop_ev, overruns;
    uint32_t rumble_total;
    mutex_enter_blocking(&g_m);
    last_seq = g_s.last_seq;
    crc_err = g_s.crc_err;
    drop_ev = g_s.drop_ev;
    overruns = g_s.overruns;
    perrcode = g_s.perrcode;
    mutex_exit(&g_m);
    if (usb_wired_is_configured()) flags |= ST_USB_MOUNTED;
    if (probe_hid_cid != 0u || usb_wired_handshake_done()) flags |= ST_SWITCH_READY;
    if (s_neutral_hold) flags |= ST_TIMEOUT_NEUTRAL;
    if (s_wdt_recovered) flags |= ST_WDT_RECOVERED;
    if (overruns > 0u) flags |= ST_UART_OVERRUN;
    if (s_wired) flags |= ST_WIRED_MODE;
    if (probe_hid_cid != 0u) flags |= ST_BT_CONNECTED;
    rumble_total = bcon_usb_rumble_n + bcon_bt_rumble_n;
    if (rumble_total != s_rumble_reported) {
        flags |= ST_RUMBLE_SEEN;
        s_rumble_reported = rumble_total;
    }
    v3_pack_status(flags, last_seq, (uint16_t)crc_err, (uint16_t)drop_ev,
                   (g_vs.errcode != 0u) ? g_vs.errcode : perrcode, payload);
    // 要求元輸送へだけ送る (dual送出禁止)。周期分は後段の呼出側が輸送を決める。
    tx_frame(T_STATUS, payload, 7);
    tx_frame(T_CONTROLLER_INFO, &s_active_emulate, 1);
}

// ---------------- Core0: FX実行 (dispatch受理の効果) ----------------
// 注意: BT未初期化 (有線起動) では電波系FXは拒否する (gap/hci呼出不可)。
static void exec_fx(uint32_t now_ms) {
    switch (g_vs.fx) {
        case FX_NONE:
            break;
        case FX_CAPTURE_START:
            if (!s_bt_init || !link_cap_start(g_vs.fx_arg)) {
                g_vs.errcode = (uint8_t)(0x10u | (T_CAPTURE_START & 0x0Fu));
            }
            break;
        case FX_BEACON_START:
            if (!s_bt_init || !link_beacon_start()) {
                g_vs.errcode = (uint8_t)(0x10u | (T_BEACON_START & 0x0Fu));
            }
            break;
        case FX_COLOR_SET:
            memcpy(spi_color_6050, g_vs.color, 12);
            store_color();
            probe_color_set_count++;
            break;
        case FX_KEY_DELETE:
            if (s_bt_init) {
                gap_delete_all_link_keys();
            }
            store_host_forget();
            probe_line("keys deleted (classic + host tag)");
            break;
        case FX_RECONNECT:
            // 待機状態 (page予算切れ) の明示解除。無線起動時のみ意味を持つ。
            if (s_bt_init) {
                link_rearm_reconnect();
            }
            break;
        case FX_WIRED_MODE: {
            bool w = g_vs.fx_arg != 0u;
            if (w == s_wired) {
                break; // 変化なし。再起動しない。
            }
            s_wired = w;
            store_wired(w);
            usb_wired_set_enabled(w);
            if (s_bt_init) {
                link_apply_wired_mode(w);
            }
            // 切替は再起動で適用 (CYW43/BTstackの有無が起動時確定のため)。
            // 同一tickのoutbox flush後に落ちるよう500ms猶予。
            s_reboot_at = now_ms + 500u;
            probe_line(w ? "WIRED_MODE=1 -> reboot to wired"
                         : "WIRED_MODE=0 -> reboot to wireless");
            break;
        }
        case FX_EMULATE_MODE: {
            uint8_t role = g_vs.fx_arg;
            char el[40];
            if (role == s_emulate) {
                break; // 変化なし。再起動しない。
            }
            s_emulate = role;
            store_emulate(role);
            // STATE ingestはrole非依存u32のまま; roleはCore0 pack/output
            // (poll_tickの素u32保持→hid.cのrole pack) のみに効く。
            // cross-core handoffなし。BTstack/CYW43/descriptorが起動時確定の
            // ため再起動適用 (WIRED_MODEと同型)。usb/link呼出はしない。
            // 同一tickのoutbox flush後に落ちるよう500ms猶予。
            s_reboot_at = now_ms + 500u;
            snprintf(el, sizeof(el), "EMULATE=%u -> reboot to apply",
                     (unsigned)role); // role idのみ (MAC/LTKは出さない)
            probe_line(el);
            break;
        }
        case FX_BAUD_SET: {
            // B §3: ACK (STATUS) はdispatch時にqueue済みで旧rate送信。
            // 要求元がCDCならUART rateだけ切り替え、ACKはCDCへ (拒否しない)。
            // BREAKはUART専用でCDC路に影響なし。store_baudはUART確定路のみ。
            uint8_t idx = g_vs.fx_arg;
            uint8_t cur;
            mutex_enter_blocking(&g_m);
            cur = g_s.baud_idx;
            mutex_exit(&g_m);
            if (!baud_idx_valid(idx)) {
                g_vs.errcode = 0x16u; // 二重防御 (dispatchで弾済みのはず)
            } else if (idx != cur) {
                mutex_enter_blocking(&g_m);
                g_s.baudx_idx = idx;
                g_s.baudx_req = true;
                mutex_exit(&g_m);
            }
            break;
        }
        case FX_BOOTSEL: {
            s_bootsel_at = now_ms + 500u;
            probe_line("BOOTSEL req -> usb_boot in 500ms");
            break;
        }
    }
    g_vs.fx = FX_NONE;
}

// ---------------- Core0: outbox flush ----------------
static void flush_outbox_from(uint8_t base) {
    for (uint8_t i = base; i < g_vs.ob_n; i++) {
        v3_ob_t *o = &g_vs.ob[i];
        if (o->act == ACT_SEND_STATUS) {
            send_status();
        } else if (o->act == ACT_SEND_PONG) {
            tx_frame(T_PONG, &o->arg, 1);
        } else if (o->act == ACT_SEND_RUMBLE) {
            uint8_t ra[2];
            ra[0] = g_vs.rumble_sent_l;
            ra[1] = g_vs.rumble_sent_r;
            tx_frame(T_RUMBLE, ra, 2);
        } else if (o->act == ACT_SEND_HELLO_ACK) {
            uint8_t ack[4];
            ack[0] = PROTO_VER;
            ack[1] = FW_MAJOR;
            ack[2] = FW_MINOR;
            ack[3] = g_vs.result;
            tx_frame(T_HELLO_ACK, ack, 4);
        } else if (o->act == ACT_SEND_PLAYER_INFO) {
            uint8_t pi[2];
            pi[0] = g_vs.player_sent_lamp;
            pi[1] = g_vs.player_sent_flags;
            tx_frame(T_PLAYER_INFO, pi, 2);
        } else if (o->act == ACT_SEND_COLOR_INFO) {
            // RAM読出のみ (Flash書込なし)。13B目は送出対象外。
            tx_frame(T_COLOR_INFO, spi_color_6050, 12);
        }
    }
    g_vs.ob_n = base;
}

static void flush_outbox(void) {
    flush_outbox_from(0u);
}

// ---------------- Core0: LOG_UART BOOTSEL行 (開発用・単独UART運用) ----------------
// UART0だけ繋いだ状態でもBOOTSELに入れるよう、LOG_RXを行単位でpollする。
// 改行終端で行内に "bootsel" (大小不問) があればDATA側T_BOOTSELと同一の
// s_bootsel_atをarmする。TXログとは独立 (RXのみ消費)。
static char s_logline[32];
static uint8_t s_logline_n;
static void poll_log_bootsel(uint32_t now) {
    bool matched;
    uint8_t k;
    while (uart_is_readable(LOG_UART)) {
        int c = uart_getc(LOG_UART);
        if (c == '\r' || c == '\n') {
            matched = false;
            if (s_logline_n >= 7u) {
                for (k = 0u; k + 7u <= s_logline_n; k++) {
                    if ((s_logline[k] | 0x20) == 'b' &&
                        (s_logline[k + 1u] | 0x20) == 'o' &&
                        (s_logline[k + 2u] | 0x20) == 'o' &&
                        (s_logline[k + 3u] | 0x20) == 't' &&
                        (s_logline[k + 4u] | 0x20) == 's' &&
                        (s_logline[k + 5u] | 0x20) == 'e' &&
                        (s_logline[k + 6u] | 0x20) == 'l') {
                        matched = true;
                        break;
                    }
                }
            }
#if IMU_DUMMY
            /* Phase 0: step行でSTEP再トリガ (bootsel判定の後・クリアの前)。
             * s_loglineはNUL終端なしのためlen付きで渡す。 */
            if (imu_dummy_is_step_line(s_logline, s_logline_n)) {
                char imud_line[128];
                imu_dummy_step_trigger(now, imud_line, sizeof(imud_line));
                probe_line(imud_line);
            }
#endif
            s_logline_n = 0u;
            if (matched && s_bootsel_at == 0u) {
                s_bootsel_at = now + 500u;
                probe_line("BOOTSEL req (log) -> usb_boot in 500ms");
            }
        } else if (s_logline_n < sizeof(s_logline)) {
            s_logline[s_logline_n++] = (char)c;
        } else {
            s_logline_n = 0u;
        }
    }
}

// ---------------- Core0: CDC pump (無線CDC路のbyte列→Core0-local parser) ----------------
// g_m非保持で呼ぶこと (cdc_frame_cb内でenterするため)。1回最大256Bを一括汲み上げ。
// バッファはstatic配置 (Core0専用・非再入、2KBスタック節約)。
static uint8_t s_cdc_rx_buf[256];
static void cdc_poll_feed(uint32_t now) {
    uint32_t n;
    if (!s_cdc_armed) {
        memset(&s_cst, 0, sizeof(s_cst));
        parser_init(&s_cparser, cdc_frame_cb, NULL, &s_cst);
        s_cdc_armed = true;
    }
    if (!usb_cdc_connected()) {
        return;
    }
    if (s_cdc_fed && s_cdc_idle_gated &&
        (int32_t)(now - s_cdc_last_ms) >= (int32_t)SEQ_RESYNC_IDLE_MS) {
        link_stats_seq_resync(&s_cst);
        s_cdc_idle_gated = false;
    }
    n = usb_cdc_read_bytes(s_cdc_rx_buf, (uint32_t)sizeof(s_cdc_rx_buf));
    if (n == 0u) {
        return;
    }
    if (!s_cdc_fed) {
        // 輸送切替 (UART→CDC初回): 直前のUART基準でCDC初frameが偽欠番に
        // ならないよう自statsをresync (自statsはCDC路専用のためUART路不変)。
        link_stats_seq_resync(&s_cst);
        s_cdc_fed = true;
    }
    {
        uint32_t f0 = s_cdc_rx_frames;
        parser_feed_buf(&s_cparser, s_cdc_rx_buf, (size_t)n);
        if (s_cdc_rx_frames != f0) {
            s_cdc_last_ms = now;
            s_cdc_idle_gated = true;
            s_last_rx_transport = TR_CDC; // CDCで受理frameあり→応答はCDCへ
        }
    }
}

// Core0ミラー状態 (変化時のみmutex取得してCore1へ同期)。
static bool s_mirrored_state_accept = true;
static bool s_mirrored_bt_session = false;
static bool s_inbox_drained_this_ms = false;
static ctrl_state_t s_applied_state = { 0u, 0x800u, 0x800u, 0x800u, 0x800u };

// ---------------- Core0: 高速イベントサービス (SRAM常駐・定常時mutexゼロ) ----------------
// 有線wired_loopでは毎周(数us)、無線では1ms tickで呼ばれる。
// 520Bのbcon_shared_t丸ごとコピーを完全撤去し、変化があった要素だけ最小限取得する。
static void __not_in_flash_func(core0_fast_service)(uint32_t now) {
    bool cdc_has = false;
    bool baud_locked;

    data_uart_tx_drain();
    log_uart_drain();

    if (!s_wired) {
        usb_cdc_log_task();
        cdc_poll_feed(now);
        cdc_has = usb_cdc_connected();
    }

    // Core0 -> Core1 フラグ同期 (変化時のみmutex取得)。
    {
        bool bt_now = (probe_hid_cid != 0u);
        if (g_vs.state_accept != s_mirrored_state_accept ||
            bt_now != s_mirrored_bt_session) {
            mutex_enter_blocking(&g_m);
            g_s.state_accept = g_vs.state_accept;
            g_s.bt_session = bt_now;
            mutex_exit(&g_m);
            s_mirrored_state_accept = g_vs.state_accept;
            s_mirrored_bt_session = bt_now;
        }
    }

    // baud確定・復帰イベント (稀なイベント時のみmutex取得)。
    if (__atomic_load_n(&g_s.baud_save_req, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_s.baudx_reverted, __ATOMIC_ACQUIRE)) {
        bool save_req, rev;
        uint8_t save_idx, rev_idx;
        mutex_enter_blocking(&g_m);
        save_req = g_s.baud_save_req;
        save_idx = g_s.baud_save_idx;
        if (save_req) {
            g_s.baud_save_req = false;
        }
        rev = g_s.baudx_reverted;
        rev_idx = g_s.baudx_rev_idx;
        if (rev) {
            g_s.baudx_reverted = false;
        }
        mutex_exit(&g_m);
        if (save_req) {
            char bl[48];
            store_baud(save_idx); // 変化時のみ1 write (Core1直接flash禁止)
            snprintf(bl, sizeof(bl), "data baud=%lu locked",
                     (unsigned long)baud_bps(save_idx));
            probe_line(bl);
        }
        if (rev) {
            char br[48];
            snprintf(br, sizeof(br), "data baud=%lu reverted",
                     (unsigned long)baud_bps(rev_idx));
            probe_line(br);
        }
    }

    baud_locked = __atomic_load_n(&g_s.baud_locked, __ATOMIC_ACQUIRE);
    if (s_baud_was_locked && !baud_locked) {
        probe_line("data baud re-hunt"); // BREAK等による確定解除
    }
    s_baud_was_locked = baud_locked;
    s_baud_tx_ok = baud_locked;

    // inbox drain: ib_w != ib_r の時だけロック取得して即処理・即応答。
    if ((baud_locked || cdc_has) &&
        __atomic_load_n(&g_s.ib_w, __ATOMIC_ACQUIRE) != g_s.ib_r) {
        for (;;) {
            ib_msg_t cur;
            bool empty;
            mutex_enter_blocking(&g_m);
            empty = (g_s.ib_r == g_s.ib_w);
            if (!empty) {
                cur = g_s.ib[g_s.ib_r];
                g_s.ib_r = (uint8_t)((g_s.ib_r + 1u) % IB_N);
            }
            mutex_exit(&g_m);
            if (empty) {
                break;
            }
            s_inbox_drained_this_ms = true;
            s_last_rx_transport = (cur.tr == (uint8_t)TR_CDC) ? TR_CDC : TR_UART;
#if BCON_PERF_PROBE
            if (cur.type == 0x3Eu && cur.len == 0u) {
                usb_wired_stats_t ws;
                uint8_t perf[24];
                uint32_t vals[6];
                usb_wired_get_stats(&ws);
                vals[0] = ws.in30;
                vals[1] = ws.in0_done_n;
                vals[2] = ws.in0_dt_min_us;
                vals[3] = ws.in0_dt_max_us;
                vals[4] = ws.in0_dt_last_us;
                vals[5] = (uint32_t)((bcon_wired_imu ? 1u : 0u) |
                                     (bcon_imu_streaming ? 2u : 0u) |
                                     ((uint32_t)USB_WIRED_BINTERVAL << 8));
                memcpy(perf, vals, sizeof(perf));
                tx_frame(0x2Eu, perf, (uint8_t)sizeof(perf));
                usb_wired_reset_poll_stats();
                continue;
            }
#endif
            {
                uint8_t ob_base = g_vs.ob_n;
                (void)v3_on_frame(&g_vs, cur.type, cur.payload, cur.len, cur.seq);
                exec_fx(now);
                flush_outbox_from(ob_base);
            }
        }
        data_uart_tx_drain();
    }

    // STATE / KEYBOARD 更新 (フレーム増加時またはkb_clear時のみmutex取得)。
    {
        uint32_t sf = __atomic_load_n(&g_s.state_frames, __ATOMIC_ACQUIRE);
        uint32_t kf = __atomic_load_n(&g_s.kb_frames, __ATOMIC_ACQUIRE);
        bool kclr = __atomic_load_n(&g_s.kb_clear_req, __ATOMIC_ACQUIRE);
        if (sf != s_last_state_frames || kf != s_last_kb_frames || kclr) {
            ctrl_state_t st;
            uint8_t kb_cp[8];
            bool kb_clear;
            uint32_t sf2, kf2;
            mutex_enter_blocking(&g_m);
            st = g_s.state;
            memcpy(kb_cp, g_s.kb, sizeof(kb_cp));
            sf2 = g_s.state_frames;
            kf2 = g_s.kb_frames;
            kb_clear = g_s.kb_clear_req;
            if (kb_clear) {
                g_s.kb_clear_req = false;
            }
            mutex_exit(&g_m);

            if (kb_clear) {
                usb_wired_keyboard_reset();
            }
            if (sf2 != s_last_state_frames) {
                bool changed = (st.buttons != s_applied_state.buttons ||
                                st.lx != s_applied_state.lx ||
                                st.ly != s_applied_state.ly ||
                                st.rx != s_applied_state.rx ||
                                st.ry != s_applied_state.ry);
                if (changed) {
                    uint8_t pb[3];
                    ctrl_pack_btn3(&st, pb);
                    bcon_btn[0] = pb[0];
                    bcon_btn[1] = pb[1];
                    bcon_btn[2] = pb[2];
                    bcon_lx = st.lx;
                    bcon_ly = st.ly;
                    bcon_rx = st.rx;
                    bcon_ry = st.ry;
                    probe_btn[0] = pb[0];
                    probe_btn[1] = pb[1];
                    probe_btn[2] = pb[2];
                    probe_lx = st.lx;
                    probe_ly = st.ly;
                    probe_rx = st.rx;
                    probe_ry = st.ry;
                    probe_procon_u32 = st.buttons;
                    s_applied_state = st;
                    if (!s_wired) {
                        probe_notify_input_changed(now);
                    }
                }
                s_last_state_frames = sf2;
                s_last_state_ms = now;
                if (s_neutral_hold) {
                    s_neutral_hold = false;
                }
            }
            if (kf2 != s_last_kb_frames || kb_clear) {
                memcpy(bcon_kb, kb_cp, sizeof(bcon_kb));
                if (s_last_kb_frames == 0u && kf2 > 0u) {
                    probe_line("KEYBOARD rx");
                }
                s_last_kb_frames = kf2;
            }
        }
    }

    // IMU新着の即時検知 (core0_slow_1msを待たず15msモードへ切替)。
    if (!bcon_imu_streaming &&
        __atomic_load_n(&g_s.imu_pending.valid, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&g_s.imu_pending.frames, __ATOMIC_ACQUIRE) != s_last_imu_frames) {
        bcon_imu_streaming = true;
    }

    // 正常受信でCONFIG拒否コードを戻す (spec §5.5)。種別を問わない。
    {
        uint32_t fr = __atomic_load_n(&g_s.frames, __ATOMIC_ACQUIRE);
        if (fr != s_last_frames) {
            s_last_frames = fr;
            if (g_vs.errcode != 0u && fr > 0u) {
                g_vs.errcode = 0u;
            }
        }
    }
}

// ---------------- Core0: 1ms 周期ハウスキーピング (timeout/telemetry/WDT/reboot) ----------------
static void core0_slow_1ms(uint32_t now) {
    bool baud_locked = __atomic_load_n(&g_s.baud_locked, __ATOMIC_ACQUIRE);
    bool cdc_has = (!s_wired) && usb_cdc_connected();

    if (!s_inbox_drained_this_ms) {
        if (cdc_has) {
            s_last_rx_transport = TR_CDC;
        } else if (baud_locked) {
            s_last_rx_transport = TR_UART;
        }
    }
    s_inbox_drained_this_ms = false;

    g_vs.cap_valid = probe_cap_valid;
    g_vs.player_lamp = probe_player_id;
    {
        uint8_t gyro_sel = 0u;
        uint8_t accel_sel = 0u;
        usb_imu_get_sensitivity(&gyro_sel, &accel_sel);
        g_vs.player_flags = (uint8_t)(
            ((probe_imu_enabled || bcon_wired_imu) ? 0x01u : 0u) |
            (probe_vibration_enabled ? 0x02u : 0u) |
            (probe_cap_valid ? 0x04u : 0u) |
            (uint8_t)((gyro_sel & 3u) << 3) |
            (uint8_t)((accel_sel & 3u) << 5) |
            (usb_imu_sensitivity_seen() ? 0x80u : 0u));
    }
    g_vs.player_valid = probe_player_seen;
    v3_player_tick(&g_vs);
    if (s_wired) {
        usb_wired_feed_player(&g_vs);
    }
    g_vs.rumble_l = probe_rumble_l;
    g_vs.rumble_r = probe_rumble_r;
    g_vs.rumble_valid = probe_rumble_seen;
    v3_rumble_tick(&g_vs);
    flush_outbox();

    // 200ms timeout-neutral (spec §8)。
    if (!s_neutral_hold &&
        (int32_t)(now - s_last_state_ms) >= (int32_t)TIMEOUT_NEUTRAL_MS) {
        bool live;
        bool kb_live = false;
        mutex_enter_blocking(&g_m);
        live = (g_s.state.buttons != 0u || g_s.state.lx != 0x800u ||
                g_s.state.ly != 0x800u || g_s.state.rx != 0x800u ||
                g_s.state.ry != 0x800u);
        {
            int k;
            for (k = 0; k < 8; k++) {
                if (g_s.kb[k] != 0u) {
                    kb_live = true;
                    break;
                }
            }
        }
        if (live) {
            g_s.state.buttons = 0u;
            g_s.state.lx = g_s.state.ly = 0x800u;
            g_s.state.rx = g_s.state.ry = 0x800u;
        }
        if (kb_live) {
            memset(g_s.kb, 0, sizeof(g_s.kb));
        }
        mutex_exit(&g_m);
        if (live) {
            bcon_btn[0] = bcon_btn[1] = bcon_btn[2] = 0u;
            bcon_lx = bcon_ly = 0x800u;
            bcon_rx = bcon_ry = 0x800u;
            s_applied_state.buttons = 0u;
            s_applied_state.lx = s_applied_state.ly = 0x800u;
            s_applied_state.rx = s_applied_state.ry = 0x800u;
        }
        if (kb_live) {
            memset(bcon_kb, 0, sizeof(bcon_kb));
            usb_wired_keyboard_reset();
        }
        if (live || kb_live ||
            probe_btn[0] != 0u || probe_btn[1] != 0u || probe_btn[2] != 0u) {
            probe_input_reset();
            probe_request_send();
            probe_line("timeout-neutral");
        }
        s_neutral_hold = true;
    }

    // IMU timeout (§5.13)。validになるまではロック取得ゼロ。
    if (__atomic_load_n(&g_s.imu_pending.valid, __ATOMIC_ACQUIRE)) {
        uint32_t imu_frames = __atomic_load_n(&g_s.imu_pending.frames, __ATOMIC_ACQUIRE);
        uint32_t imu_pending = __atomic_load_n(&g_s.imu_pending.pending, __ATOMIC_ACQUIRE);
        if (imu_frames != s_last_imu_frames) {
            s_last_imu_frames = imu_frames;
            s_last_imu_ms = now;
            s_imu_static_latched = false;
            bcon_imu_streaming = true;
        }
        if (imu_pending == 0u) {
            s_imu_pending_since_ms = 0u;
        } else if (s_imu_pending_since_ms == 0u) {
            s_imu_pending_since_ms = now;
        }
        if (imu_pending != 0u &&
            (int32_t)(now - s_imu_pending_since_ms) >= (int32_t)IMU_GYRO_ZERO_MS) {
            mutex_enter_blocking(&g_m);
            if (g_s.imu_pending.frames == imu_frames) {
                imu3_drop_pending(&g_s.imu_pending);
                s_imu_pending_since_ms = 0u;
            } else {
                s_imu_pending_since_ms = now;
            }
            mutex_exit(&g_m);
        }
        if (!s_imu_static_latched &&
            (int32_t)(now - s_last_imu_ms) >= (int32_t)IMU_STATIC_MS) {
            mutex_enter_blocking(&g_m);
            if (g_s.imu_pending.frames == imu_frames) {
                imu3_set_static(&g_s.imu_pending);
                s_imu_static_latched = true;
                bcon_imu_streaming = false;
            }
            mutex_exit(&g_m);
        }
    }

    if (!s_wired) {
        probe_poll_input_retry(now);
        link_poll(now);
    }
    watchdog_update();
    poll_log_bootsel(now);
    data_uart_tx_drain();
    log_uart_drain();

    if (s_bootsel_at != 0u && (int32_t)(now - s_bootsel_at) >= 0) {
        probe_line("rebooting to BOOTSEL...");
        data_uart_tx_flush_bounded(40u);
        log_uart_flush_bounded(40u);
        sleep_ms(10);
        reset_usb_boot(0, 0);
        while (1) tight_loop_contents();
    }
    if (s_reboot_at != 0u && (int32_t)(now - s_reboot_at) >= 0) {
        probe_line("rebooting to apply WIRED_MODE...");
        data_uart_tx_flush_bounded(40u);
        log_uart_flush_bounded(40u);
        sleep_ms(10);
        watchdog_reboot(0, 0, 0);
        while (1) tight_loop_contents();
    }
}

// ---------------- Core0: 無線イベント駆動ループ (BTstack 1ms/実2msタイマ依存を撤廃) ----------------
// BTstack/CYW43は async_context_threadsafe_background (低優先度IRQ) で自律動作する。
// 本ループはCore0メインスレッドで USB-CDC / Core1 UART1 / TXリングのイベントをロックフリー監視し、
// イベント発生時および1ms境界のみ async_context ロック下で即時ポンプする。
static inline bool wireless_has_fast_work(void) {
    if (usb_cdc_has_work()) {
        return true;
    }
    if (__atomic_load_n(&g_s.frames, __ATOMIC_ACQUIRE) != s_last_frames) {
        return true;
    }
    if (__atomic_load_n(&g_s.ib_w, __ATOMIC_ACQUIRE) != g_s.ib_r) {
        return true;
    }
    if (__atomic_load_n(&g_s.state_frames, __ATOMIC_ACQUIRE) != s_last_state_frames) {
        return true;
    }
    if (__atomic_load_n(&g_s.kb_frames, __ATOMIC_ACQUIRE) != s_last_kb_frames) {
        return true;
    }
    if (__atomic_load_n(&g_s.kb_clear_req, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_s.baud_save_req, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&g_s.baudx_reverted, __ATOMIC_ACQUIRE)) {
        return true;
    }
    if (s_u1_r != s_u1_w && uart_is_writable(DATA_UART)) {
        return true;
    }
    if (s_u0_r != s_u0_w && uart_is_writable(LOG_UART)) {
        return true;
    }
    return false;
}

static void __not_in_flash_func(wireless_run_loop)(async_context_t *ctx) {
    uint64_t t0_us = to_us_since_boot(get_absolute_time());
    uint32_t now_ms = (uint32_t)(t0_us / 1000u);
    uint32_t ms_base_us = (uint32_t)(t0_us - (t0_us % 1000u));
    uint32_t last_ms = now_ms;
    for (;;) {
        uint32_t now_us = time_us_32();
        uint32_t du = (uint32_t)(now_us - ms_base_us);
        if (du >= 1000u) {
            if (du >= 64000u) {
                uint32_t add = du / 1000u;
                ms_base_us += add * 1000u;
                now_ms += add;
            } else {
                do {
                    ms_base_us += 1000u;
                    now_ms++;
                    du -= 1000u;
                } while (du >= 1000u);
            }
        }
        bool tick_1ms = (now_ms != last_ms);
        if (tick_1ms || wireless_has_fast_work()) {
            async_context_acquire_lock_blocking(ctx);
            usb_wired_pump();
            core0_fast_service(now_ms);
            if (tick_1ms) {
                last_ms = now_ms;
                core0_slow_1ms(now_ms);
            }
            usb_wired_pump();
            async_context_release_lock(ctx);
        } else {
            tight_loop_contents();
        }
    }
}
// ---------------- Core0: report同期IMU handoff (main.c所有) ----------------
// 0x30生成時に呼ぶ。pendingを1回だけ消費し、3スロット+最新値を返す。
// wired usb_wired.c と無線 bt/hid.c が同じ実装を使う。0x21応答は呼ばない。
bool __not_in_flash_func(bcon_imu_take3)(int16_t out3[IMU3_SLOTS][IMU3_AXES],
                                         int16_t out[IMU3_AXES])
{
    bool ok;
    uint32_t now;
    if (!__atomic_load_n(&g_s.imu_pending.valid, __ATOMIC_ACQUIRE)) {
        return false;
    }
    now = to_ms_since_boot(get_absolute_time());
    mutex_enter_blocking(&g_m);
    {
        uint32_t frames = g_s.imu_pending.frames;
        if (frames != s_last_imu_frames) {
            // 初回サンプル直後にpoll_tickを待たずレポートしてもstatic値で
            // 上書きしないよう、ここでも受信時刻を進める。
            s_last_imu_frames = frames;
            s_last_imu_ms = now;
            s_imu_static_latched = false;
            bcon_imu_streaming = true;
            if (g_s.imu_pending.pending != 0u) {
                s_imu_pending_since_ms = now;
            }
        }
    }
    if (g_s.imu_pending.pending != 0u) {
        if (s_imu_pending_since_ms == 0u) {
            s_imu_pending_since_ms = now;
        } else if ((int32_t)(now - s_imu_pending_since_ms) >=
                   (int32_t)IMU_GYRO_ZERO_MS) {
            // 100ms超の遅延レポート: 古い動きを再生せず、以後の新着だけ使う。
            imu3_drop_pending(&g_s.imu_pending);
            s_imu_pending_since_ms = 0u;
        }
    }
    if (g_s.imu_pending.valid && !s_imu_static_latched &&
        (int32_t)(now - s_last_imu_ms) >= (int32_t)IMU_STATIC_MS) {
        imu3_set_static(&g_s.imu_pending);
        s_imu_static_latched = true;
        bcon_imu_streaming = false;
    }
    ok = imu3_take(&g_s.imu_pending, out3, out);
    if (ok) {
        s_imu_pending_since_ms = 0u;
    }
    mutex_exit(&g_m);
    return ok;
}

// USB HID送信失敗時だけ、生成済みの3スロットを未送信分として戻す。
// 新着サンプルより古い順序を保ち、合計角度を落とさない。
void bcon_imu_requeue3(const int16_t slots[IMU3_SLOTS][IMU3_AXES])
{
    uint32_t now = to_ms_since_boot(get_absolute_time());
    mutex_enter_blocking(&g_m);
    imu3_requeue(&g_s.imu_pending, slots);
    if (g_s.imu_pending.pending != 0u) {
        s_imu_pending_since_ms = now;
    }
    mutex_exit(&g_m);
}

// ---------------- Core0: BTstack timers ----------------
static uint8_t hid_service_buffer[700];
static uint8_t pnp_service_buffer[200];

static btstack_packet_callback_registration_t hci_events;
static btstack_timer_source_t stats_timer;
static btstack_timer_source_t empty_timer;
static btstack_timer_source_t reconnect_timer;

/* Death-B恒久対策の可観測性: PRIMASKをBCONに出す (0=IRQ開)。store側guardと対。 */
static uint32_t pm_rd(void)
{
    uint32_t r;
    __asm volatile ("mrs %0, primask" : "=r" (r) ::);
    return r;
}

// 行バッファは静的に置く (Core0専用・非再入。2KBスタック節約、send_status参照)。
static char s_stats_line[448];
#if BCON_USB_DIAG
static char s_stats_uline[256];
#endif
static void stats_print(void) {
    char *line = s_stats_line;
    usb_wired_stats_t ws;
    uint32_t ib_drop, frames, crc_err, drop_ev, overruns, kb_frames, iters;
    uint8_t baud_idx;
    bool baud_locked;
    mutex_enter_blocking(&g_m);
    ib_drop = g_s.ib_drop;
    frames = g_s.frames;
    crc_err = g_s.crc_err;
    drop_ev = g_s.drop_ev;
    overruns = g_s.overruns;
    kb_frames = g_s.kb_frames;
    iters = g_s.iters;
    baud_idx = g_s.baud_idx;
    baud_locked = g_s.baud_locked;
    mutex_exit(&g_m);
    usb_wired_get_stats(&ws);
    snprintf(line, sizeof(s_stats_line),
             "BCON t=%lus hs=%d cfg=%d cdc=%d/%d lgd=%lu cid=%u wired=%d "
             "cap=%d/%d/%d res=%d err=%02x rum=%lu+%lu "
              "ibdrop=%lu obdrop=%u frames=%lu crc=%lu drop=%lu ovr=%lu "
               "rx80=%lu tx81=%lu tx21=%lu in30=%lu kb=%lu kbr=%lu kbd=%lu kbs=%lu kbp=%d kbdrop=%lu iters=%lu pm=%lu "
               "baud=%u%c",
              (unsigned long)(to_ms_since_boot(get_absolute_time()) / 1000),
             usb_wired_handshake_done() ? 1 : 0,
             usb_wired_is_configured() ? 1 : 0,
             usb_cdc_connected() ? 1 : 0,
             usb_cdc_log_ready() ? 1 : 0,
             (unsigned long)usb_cdc_log_dropped(),
             (unsigned)probe_hid_cid, s_wired ? 1 : 0,
             probe_cap_valid ? 1 : 0, probe_scanning ? 1 : 0,
             probe_beacon ? 1 : 0,
             g_vs.result, g_vs.errcode,
             (unsigned long)bcon_usb_rumble_n,
             (unsigned long)bcon_bt_rumble_n,
             (unsigned long)ib_drop, g_vs.ob_dropped,
             (unsigned long)frames, (unsigned long)crc_err,
             (unsigned long)drop_ev, (unsigned long)overruns,
              (unsigned long)ws.rx80, (unsigned long)ws.tx81,
              (unsigned long)ws.tx21, (unsigned long)ws.in30,
              (unsigned long)ws.kb_out,
              (unsigned long)kb_frames,
              (unsigned long)ws.kb_done,
              (unsigned long)ws.kb_set,
              ws.kb_proto_seen ? (int)ws.kb_proto : -1,
              (unsigned long)ws.kb_drop,
              (unsigned long)iters, (unsigned long)pm_rd(),
              (unsigned)baud_idx, baud_locked ? 'L' : 'H');
    probe_line(line);
#if BCON_USB_DIAG
    /* USB dock観測用 (診断ビルド時のみ有効)。 */
    {
        char *uline = s_stats_uline;
        snprintf(uline, sizeof(s_stats_uline),
                 "UHB mnt=%lu unm=%lu rx80=%lu last80=%02x "
                 "h80=%02x%02x%02x%02x h01=%02x%02x%02x%02x "
                 "f8n=%u f8=%02x%02x%02x%02x unk=%02x/%u "
                 "tx81=%lu tx21=%lu ep=%lu ctl=%lu short=%u",
                 (unsigned long)ws.mount, (unsigned long)ws.unmount,
                 (unsigned long)ws.rx80, ws.last80,
                 ws.hist[0], ws.hist[1], ws.hist[2], ws.hist[3],
                 ws.hist01[0], ws.hist01[1], ws.hist01[2], ws.hist01[3],
                 ws.first8_n,
                 ws.first8_n > 0u ? ws.first8[0] : 0u,
                 ws.first8_n > 1u ? ws.first8[1] : 0u,
                 ws.first8_n > 2u ? ws.first8[2] : 0u,
                 ws.first8_n > 3u ? ws.first8[3] : 0u,
                 ws.unk_id, ws.unk_n,
                 (unsigned long)ws.tx81, (unsigned long)ws.tx21,
                 (unsigned long)ws.ep_rx, (unsigned long)ws.ctl_rx,
                 ws.short_n);
        probe_line(uline);
    }
#endif
    if (g_vs.auto_status) {
        // STATUS周期 (auto_status 1Hz): 要求元輸送へ (drain路の投入路タグ優先)。
        // ここでは上書きしない (周期tickがdrainなしで走るとCDC既定へ倒れ、
        // 直後のUART要求応答をCDCへ誤送するため)。
        send_status();
    }
}

static void stats_handler(btstack_timer_source_t *ts) {
    stats_print();
    btstack_run_loop_set_timer(ts, 1000);
    btstack_run_loop_add_timer(ts);
}

static void empty_handler(btstack_timer_source_t *ts) {
    if (probe_hid_cid != 0u) {
        // 送信ゲート試験は終了 (無罪確定のため復帰)。TLV停止のみ継続。
        hid_device_request_can_send_now_event(probe_hid_cid);
    }
    btstack_run_loop_set_timer(ts, probe_send_interval_ms());
    btstack_run_loop_add_timer(ts);
}

// ---------------- Core0: BT packet handlers (wakecon同等) ----------------
static void handle_bt_ready(uint8_t *packet) {
    char msg[96];
    (void)packet;
    if (btstack_event_state_get_state(packet) != HCI_STATE_WORKING) {
        link_note_bt_working(false);
        return;
    }
    link_note_bt_working(true);
    probe_line("BT READY");
    snprintf(msg, sizeof(msg), "link keys=%d", link_key_count());
    probe_line(msg);
    if (probe_host_known) {
        /* remove-before-add: idempotent, no-op when unscheduled */
        btstack_run_loop_remove_timer(&reconnect_timer);
        btstack_run_loop_set_timer(&reconnect_timer, 2000);
        btstack_run_loop_add_timer(&reconnect_timer);
    } else {
        probe_line("no host. pair from Switch Change-Grip screen");
    }
    probe_line(probe_cap_valid ? "cap saved. send BEACON_START" :
                                 "cap none. send CAPTURE_START");
}

static void handle_conn_complete(uint8_t *packet) {
    char msg[96];
    uint8_t cst = hci_event_connection_complete_get_status(packet);
    snprintf(msg, sizeof(msg), "conn status=0x%02x%s", cst,
             (cst == ERROR_CODE_SUCCESS) ? " ok" : " FAIL");
    probe_line(msg);
    if (cst == 0x04u) {
        probe_line("0x04=Page Timeout (peer silent)");
    }
    if (cst != ERROR_CODE_SUCCESS) {
        return;
    }
    probe_connected_at_ms = to_ms_since_boot(get_absolute_time());
    probe_ssp_count = 0u;
}

static void handle_disc(uint8_t *packet) {
    char msg[96];
    uint8_t reason =
        hci_event_disconnection_complete_get_reason(packet);
    uint32_t held_ms = to_ms_since_boot(get_absolute_time()) -
        probe_connected_at_ms;
    snprintf(msg, sizeof(msg), "disc reason=0x%02x held=%lums",
             reason, (unsigned long)held_ms);
    probe_line(msg);
    if (reason == 0x05u && probe_ssp_count == 0u && held_ms < 200u) {
        probe_line("console stall (no SSP). power OFF Switch, or K + re-pair");
    } else if (probe_ssp_count > 0u) {
        snprintf(msg, sizeof(msg), "ssp=%u ok", probe_ssp_count);
        probe_line(msg);
    }
    probe_hid_cid = 0u;
    link_note_disconnected();
    probe_line("reconnect armed");
}

static void handle_hid_meta(uint8_t *packet) {
    char msg[96];
    uint8_t sub = hci_event_hid_meta_get_subevent_code(packet);
    switch (sub) {
        case HID_SUBEVENT_CONNECTION_OPENED: {
            uint8_t st =
                hid_subevent_connection_opened_get_status(packet);
            if (st != ERROR_CODE_SUCCESS) {
                snprintf(msg, sizeof(msg),
                         "hid open FAIL status=0x%02x", st);
                probe_line(msg);
                if (st == 0x66u || st == 0x6au) {
                    probe_line("0x66/0x6a=refused security. "
                               "delete pairing on BOTH sides + re-pair");
                }
                probe_hid_cid = 0u;
                link_note_disconnected();
                break;
            }
            probe_hid_cid =
                hid_subevent_connection_opened_get_hid_cid(packet);
            probe_hid_reset();
            {
                bd_addr_t a;
                hid_subevent_connection_opened_get_bd_addr(packet, a);
                store_host(a);
                snprintf(msg, sizeof(msg), "hid open. host %s saved",
                         bd_addr_to_str(a));
                probe_line(msg);
            }
            link_mark_connected();
            break;
        }
        case HID_SUBEVENT_CONNECTION_CLOSED:
            probe_hid_cid = 0u;
            link_note_disconnected();
            probe_line("hid closed");
            break;
        case HID_SUBEVENT_CAN_SEND_NOW:
            probe_can_send_now();
            break;
        default:
            snprintf(msg, sizeof(msg), "hid sub=0x%02x", sub);
            probe_line(msg);
            break;
    }
}

static void packet_handler(uint8_t packet_type, uint16_t channel,
                           uint8_t *packet, uint16_t size) {
    uint8_t ev;
    (void)channel;
    (void)size;
    ev = hci_event_packet_get_type(packet);
    // LE 切断は Classic 側の処理へ落とさない。
    if (ev == HCI_EVENT_DISCONNECTION_COMPLETE &&
        link_is_le(hci_event_disconnection_complete_get_connection_handle(
            packet))) {
        link_le_packet(packet_type, packet, size);
        return;
    }
    link_le_packet(packet_type, packet, size);
    // SSP/pairing可視化 (wakecon同等。鍵の秘密は出さない)。
    // 0x31/0x36=SSP begin/end、0x32/0x33もSSP。0x0e=BDADDR応答。
    if (ev == 0x31u || ev == 0x32u || ev == 0x33u || ev == 0x36u) {
        if (probe_ssp_count < 255u) {
            probe_ssp_count++;
        }
    }
    if (ev == 0x0eu && size >= 12u && packet[3] == 0x01u &&
        packet[4] == 0x09u && packet[5] == 0x10u) {
        char msg[96];
        snprintf(msg, sizeof(msg), "BDADDR=%02x%02x%02x%02x%02x%02x",
                 packet[11], packet[10], packet[9],
                 packet[8], packet[7], packet[6]);
        probe_line(msg);
    }
    switch (ev) {
        case BTSTACK_EVENT_STATE:
            handle_bt_ready(packet);
            break;
        case HCI_EVENT_CONNECTION_REQUEST: {
            // 接続要求元の直接記録 (行為不変)。
            // peer BD_ADDR程度は可 (秘密は出さない)。
            bd_addr_t a;
            char msg[64];
            hci_event_connection_request_get_bd_addr(packet, a);
            snprintf(msg, sizeof(msg), "conn request peer=%02x%02x%02x%02x%02x%02x lt=%u",
                     a[0], a[1], a[2], a[3], a[4], a[5],
                     (unsigned)hci_event_connection_request_get_link_type(packet));
            probe_line(msg);
            break;
        }
        case HCI_EVENT_CONNECTION_COMPLETE:
            handle_conn_complete(packet);
            break;
        case HCI_EVENT_DISCONNECTION_COMPLETE:
            handle_disc(packet);
            break;
        case HCI_EVENT_HID_META:
            handle_hid_meta(packet);
            break;
        case GAP_EVENT_ADVERTISING_REPORT:
            if (packet_type == HCI_EVENT_PACKET) {
                link_cap_report(packet);
            }
            break;
        // 認証交換の直接記録 (行為不変)。鍵の秘密は出さない。
        case HCI_EVENT_LINK_KEY_REQUEST: {
            bd_addr_t a;
            char msg[64];
            hci_event_link_key_request_get_bd_addr(packet, a);
            snprintf(msg, sizeof(msg), "linkkey req peer=%02x%02x%02x%02x%02x%02x",
                     a[0], a[1], a[2], a[3], a[4], a[5]);
            probe_line(msg);
            break;
        }
        case HCI_EVENT_AUTHENTICATION_COMPLETE: {
            char msg[64];
            uint8_t auth_status =
                hci_event_authentication_complete_get_status(packet);
            snprintf(msg, sizeof(msg), "auth complete status=0x%02x",
                     auth_status);
            probe_line(msg);
            if (auth_status != 0) {
                /* Stale key: forget it so the next attempt re-pairs cleanly. */
                gap_delete_all_link_keys();
                probe_line("auth fail: keys dropped, re-pair");
            } else {
                /* 認証成功直後の鍵DB件数。0 のままなら BTstack が
                 * LINK_KEY_NOTIFICATION を保存しなかったということ
                 * (接続参照失敗 / bonding フラグ / security level の
                 * いずれかなのを切り分ける唯一の観測点)。鍵そのものは出さない。 */
                snprintf(msg, sizeof(msg), "auth ok. link keys=%d",
                         link_key_count());
                probe_line(msg);
            }
            break;
        }
        case HCI_EVENT_ENCRYPTION_CHANGE: {
            char msg[64];
            snprintf(msg, sizeof(msg), "encrypt change status=0x%02x en=%u",
                     hci_event_encryption_change_get_status(packet),
                     (unsigned)hci_event_encryption_change_get_encryption_enabled(packet));
            probe_line(msg);
            break;
        }
        default:
            break;
    }
}

// 有線起動のCore0 loop (完全イベント駆動・SRAM常駐・1ms量子化撤廃)。
// CYW43給電中はSwitch 2ドックがUSB列挙しない実測のため、有線時は
// 無線一式を上げない。無線への切替は再起動適用。
static void __not_in_flash_func(wired_run_loop)(void) {
    uint64_t t0_us = to_us_since_boot(get_absolute_time());
    uint32_t now_ms = (uint32_t)(t0_us / 1000u);
    uint32_t ms_base_us = (uint32_t)(t0_us - (t0_us % 1000u));
    uint32_t last_ms = now_ms;
    uint32_t last_log = now_ms;
    for (;;) {
        uint32_t now_us = time_us_32();
        uint32_t du = (uint32_t)(now_us - ms_base_us);
        if (du >= 1000u) {
            if (du >= 64000u) {
                uint32_t add = du / 1000u;
                ms_base_us += add * 1000u;
                now_ms += add;
            } else {
                do {
                    ms_base_us += 1000u;
                    now_ms++;
                    du -= 1000u;
                } while (du >= 1000u);
            }
        }
        core0_fast_service(now_ms);
        usb_wired_task_us(now_us, now_ms);
        if (now_ms != last_ms) {
            last_ms = now_ms;
            core0_slow_1ms(now_ms);
            if ((uint32_t)(now_ms - last_log) >= 1000u) {
                last_log = now_ms;
                stats_print();
            }
        }
    }
}

static void wired_loop(void) {
#if POKECON_INPUT
    printf("ready. feed UART1 GP4/5 %lu baud pokecon lines. log=UART0 115200\n",
           (unsigned long)s_boot_baud);
#else
    printf("ready. feed UART1 GP4/5 %lu baud v3 frames. log=UART0 115200\n",
           (unsigned long)s_boot_baud);
#endif
    s_log_async = true;
    watchdog_enable(2000, 1);
    wired_run_loop();
}

// ---------------- Core0 main ----------------
int main(void) {
    stdio_init_all();
    uart_init(LOG_UART, LOG_BAUD);
    gpio_set_function(LOG_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(LOG_RX_PIN, GPIO_FUNC_UART);

    printf("\n=== switch-bcon ===\n");
    // 正規手段でHardFault報告を掛ける。
    exception_set_exclusive_handler(HARDFAULT_EXCEPTION, hardfault_reporter);
    // 自コアのMSPLIM (Core1側はcore1_entryで)。
    stack_guard_install(&__StackBottom);
    // UDF疎通確認はrevert済み (動作確認OK)。

    // WDT復帰の記録 (STATUS bit3)。enable前の値を読む。
    // watchdog_caused_reboot()はwatchdog_reboot() (WIRED/EMULATE切替) でも真に
    // なる。STATUS bit3は「WDTタイムアウトで落ちた」ことだけを示したいので
    // watchdog_enable()のtimeoutに限る版を使う (SDK watchdog.h:115-126)。
    s_wdt_recovered = watchdog_enable_caused_reboot();

    // 自MAC: OUI 7C:BB:8A＋unique末尾 (wakecon link_initと同一)。
    link_init();
    {
        int k;
        for (k = 0; k < 6; k++) bcon_mac[k] = probe_addr[5 - k];
        printf("mac %02x:%02x:%02x:%02x:%02x:%02x\n",
               probe_addr[0], probe_addr[1], probe_addr[2],
               probe_addr[3], probe_addr[4], probe_addr[5]);
    }

    // TLV永続化の初期化 (host/color/cap/wired＋Classicリンク鍵)。
    // btstack_tlv_get_instance は設定した者が勝ち。未設定だと全store系が
    // サイレント無効になる (wakeconからの継承漏れ対策)。
    // Core1起動前の純RAM設定のためFlash保護は不要。
    {
        static btstack_tlv_flash_bank_t tlv_bank_ctx;
        const btstack_tlv_t *tlv_impl;
        tlv_impl = btstack_tlv_flash_bank_init_instance(
            &tlv_bank_ctx, pico_flash_bank_instance(), NULL);
        btstack_tlv_set_instance(tlv_impl, &tlv_bank_ctx);
        hci_set_link_key_db(
            btstack_link_key_db_tlv_get_instance(tlv_impl, &tlv_bank_ctx));
        printf("tlv=%d\n", (tlv_impl != NULL) ? 1 : 0);
    }

    // TLV読込はCore1起動前に済ませる (XIP直読のため保護不要)。
    store_color_load();
    store_host_load();
    store_cap_load();
    s_wired = store_wired_load_def(WIRED_DEFAULT != 0); // 未保存時の既定
    s_emulate = store_emulate_load_def(0u); // 未保存/範囲外時の既定=ProCon
    s_active_emulate = s_emulate;
    printf("wired=%d(wdef=%d) host=%d cap=%d wdt=%d emul=%u\n", s_wired ? 1 : 0, WIRED_DEFAULT,
           probe_host_known ? 1 : 0, probe_cap_valid ? 1 : 0,
           s_wdt_recovered ? 1 : 0, (unsigned)s_emulate);

    mutex_init(&g_m);
    memset(&g_s, 0, sizeof(g_s));
    g_s.state.lx = g_s.state.ly = 0x800u;
    g_s.state.rx = g_s.state.ry = 0x800u;
    g_s.state_accept = true;
    // hunt boot (B-0 Layer 0): BCBR保存値をsweep slot0に (TLV読込は
    // Core1起動前に済ませる規則に従う)。単slot構成は確定済みで起動し
    // 従来挙動 (即TX) を保つ。
    {
        uint8_t order[BAUD_N];
        uint8_t saved = 0xFFu, sb = 0u, k;
        if (store_baud_load(&sb)) {
            saved = sb;
        }
        g_s.baud_nslots =
            baud_sweep_order(saved, (uint32_t)POC_DATA_BAUD, order);
        if (g_s.baud_nslots == 0u) {
            order[0] = 0u; // 非常口 (max<115200): 115200に駐機
            g_s.baud_nslots = 1u;
        }
        for (k = 0u; k < g_s.baud_nslots; k++) {
            g_s.baud_slots[k] = order[k];
        }
        g_s.baud_idx = order[0];
        g_s.baud_locked = (g_s.baud_nslots == 1u);
        g_s.bt_session = false;
        g_s.baud_save_req = false;
        s_baud_tx_ok = g_s.baud_locked;
        s_baud_was_locked = g_s.baud_locked;
        s_boot_baud = baud_bps(order[0]);
        printf("data baud=%lu%s\n", (unsigned long)s_boot_baud,
               (g_s.baud_nslots == 1u) ? " (fixed)" :
               ((saved != 0xFFu) ? " (saved first)" : " (sweep)"));
    }
    v3_session_init(&g_vs);
    multicore_launch_core1(core1_entry);

    {
        uint32_t w0 = to_ms_since_boot(get_absolute_time());
        while (!g_core1_booted) {
            if (to_ms_since_boot(get_absolute_time()) - w0 > 2000) {
                printf("NG: core1 boot timeout\n");
                while (1) tight_loop_contents();
            }
        }
    }
    printf("core1 boot=%lu detail=%lu victim=%d\n",
           (unsigned long)g_s.boot_code, (unsigned long)g_s.boot_detail,
           (int)multicore_lockout_victim_is_initialized(1));

    // 有線起動ではBTより先にUSB (列挙前電流制限にかからないよう)。
    // roleは列挙より先に1回だけ確定 (未設定/範囲外はsetter側でProCon fallback)。
    // USB profileも起動時1回選択 (単一UF2。tud_init前に確定・reboot適用)。
    // 有線=s_wired: HID-only (Switch接続用)。無線=!s_wired: CDC-only (PC専用)。
    usb_cdc_set_profile(s_wired);
    usb_set_role(s_emulate);
    if (s_wired) {
        usb_wired_init();
        usb_wired_set_enabled(true);
        probe_line("usb profile=hid (switch)");
        wired_loop(); // 戻らない。無線一式は上げない (列挙干渉のため)。
    }
    // 以下は無線起動のみ。BTstack＋CYW43＋電波あり。
    // USBはBT初期化の後に上げる (hci_power_controlのブロック中にtud_taskを
    // 回せないと、ホストが列挙を諦めてCOMポートが出ない実測への対策)。

    if (cyw43_arch_init() != 0) {
        printf("NG: cyw43_arch_init\n");
        while (1) tight_loop_contents();
    }
    printf("cyw43 ok\n");
    link_note_hci_ready(); // ここからgap_*可 (有線起動はここへ来ない)
    usb_wired_pump();
    link_init();
    // link_initはMAC再生成のためbcon_macを掛け直す。
    {
        int k;
        for (k = 0; k < 6; k++) bcon_mac[k] = probe_addr[5 - k];
    }

    // emulate-role identity (reboot-apply): roleは起動時1回だけ解決。
    // NULL/out-of-range時はProCon行にfallback (role0配線と同一値になる)。
    // SwitchはMAC単位でペアを覚えるためrole別MACが必須。
    // personality_macはrole0で恒等 (out[5]^=0) のためProCon配線バイト不変。
    // (bcon_macはUSB側のため素MACのまま。BT addrと同一機器の注記はrole0で成立。)
    const personality_t *personality = personality_get(s_emulate);
    if (personality == NULL) {
        personality = &PERSONALITY_TABLE[(uint8_t)EMUL_ROLE_PROCON];
    }
    {
        uint8_t role_mac[6];
        personality_mac(probe_addr, s_emulate, role_mac);
        memcpy(probe_addr, role_mac, sizeof(probe_addr));
    }
    // BT送出側 (hid.c) のrole固定。STATE ingestはu32のままrole非依存;
    // roleはCore0 pack/outputのみに効く (cross-core handoffなし)。
    probe_role = s_emulate;

    /* discoverable はペアリング状態に従う (未ペアだけ 1)。常時 1 にすると
     * 本体側の候補に追加され続け、接続確認が出る。判断は link 層。 */
    link_apply_discoverable();
    gap_connectable_control(1);
    gap_set_class_of_device(personality->cod); // ProCon行=0x2508で現行値と同一
    gap_set_local_name(personality->gap_name); // ProCon行="Pro Controller"で同一
    // Switch 2 requires SNIFF acceptance: without it the console never sends
    // SUB after HID open and drops the link with 0x13 after ~1s (AB1 proven).
    gap_set_default_link_policy_settings(LM_LINK_POLICY_ENABLE_ROLE_SWITCH |
                                         LM_LINK_POLICY_ENABLE_SNIFF_MODE);
    gap_set_allow_role_switch(true);
    gap_ssp_set_io_capability(SSP_IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
    gap_ssp_set_auto_accept(true);

    usb_wired_pump();
    l2cap_init();
    sdp_init();

    // SDP HID情報はpersonality行から (ProCon行は現行define値と同一)。
    // HID名はSWITCH_HID_NAMEを維持 (row->gap_nameはGAP専用; role0同一性gate)。
    // Report descriptorバイトは全role共通・無変更 (Joyも同形のため)。
    hid_sdp_record_t hid_params = {
        personality->cod,
        33, 1, 1, 1, 0, 0, 0xFFFF, 0xFFFF, 3200,
        switch_bt_report_descriptor,
        sizeof(switch_bt_report_descriptor),
        SWITCH_HID_NAME,
    };
    memset(hid_service_buffer, 0, sizeof(hid_service_buffer));
    hid_create_sdp_record(hid_service_buffer,
                          sdp_create_service_record_handle(), &hid_params);
    btstack_assert(de_get_len(hid_service_buffer) <= sizeof(hid_service_buffer));
    sdp_register_service(hid_service_buffer);

    memset(pnp_service_buffer, 0, sizeof(pnp_service_buffer));
    device_id_create_sdp_record(pnp_service_buffer,
                                sdp_create_service_record_handle(),
                                DEVICE_ID_VENDOR_ID_SOURCE_USB,
                                personality->usb_vid, personality->usb_pid,
                                SWITCH_PRODUCT_VERSION);
    btstack_assert(de_get_len(pnp_service_buffer) <= sizeof(pnp_service_buffer));
    sdp_register_service(pnp_service_buffer);

    hid_device_init(1, sizeof(switch_bt_report_descriptor),
                    switch_bt_report_descriptor);
    hid_device_accept_truncated_hid_reports(true);
    hid_device_register_report_data_callback(&probe_report_handler);
    hid_device_register_packet_handler(&packet_handler);

    hci_events.callback = &packet_handler;
    hci_add_event_handler(&hci_events);

    hci_set_bd_addr(probe_addr); // 起動時にpersonality_mac済みrole MAC (role0は素MACと同一)
    usb_wired_pump();

    // 有線/無線の初期反映 (電波・待ち受け・USB再列挙の決定)。
    // 無線起動のため s_wired==false のはず。BT呼び出しはここからのみ。
    link_apply_wired_mode(s_wired);
    s_bt_init = true;

    /* 無線USBはここで上げる (BT初期化後・run loop前)。 */
    usb_wired_init();
    usb_wired_set_enabled(false);
    probe_line("usb profile=cdc data+log (pc)");

    btstack_run_loop_set_timer_handler(&stats_timer, &stats_handler);
    btstack_run_loop_set_timer(&stats_timer, 1000);
    btstack_run_loop_add_timer(&stats_timer);

    btstack_run_loop_set_timer_handler(&empty_timer, &empty_handler);
    btstack_run_loop_set_timer(&empty_timer, 100);
    btstack_run_loop_add_timer(&empty_timer);

    btstack_run_loop_set_timer_handler(&reconnect_timer,
                                       &link_reconnect_handler);

#if POKECON_INPUT
    printf("ready. feed UART1 GP4/5 %lu baud pokecon lines. log=UART0 115200\n",
           (unsigned long)s_boot_baud);
#else
    printf("ready. feed UART1 GP4/5 %lu baud v3 frames. log=UART0 115200\n",
           (unsigned long)s_boot_baud);
#endif

    // 生存WDT 2s (spec §8)。wireless_run_loop 内の 1ms 処理で更新。debug中は停止。
    s_log_async = true;
    watchdog_enable(2000, 1);
    wireless_run_loop(cyw43_arch_async_context());

    while (1) tight_loop_contents();
    return 0;
}
