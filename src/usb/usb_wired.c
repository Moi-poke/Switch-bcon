/* 移植元: pico-wakecon src/usb_wired.c (状態機・応答経路は同一)。
 * 有線 Pro Controller の状態機と入力レポート送信 (TinyUSB glue)。
 * 応答バイトは usb_build_81_reply() (usb_hid.h) が唯一の源。
 * 80 04 完了前は入力を送らない。80 05・抜線で handshake を落とす。
 * 変更点: 入力状態は main.c の bcon_* (bcon_btn は pack済み3B)。
 * bcon_mac は応答順 (main.cで反転済み) のためここでは反転しない。 */

#include <string.h>

#include "pico.h"
#include "pico/time.h"
#include "tusb.h"

#include <stdio.h>

#include "usb_wired.h"
#include "usb_hid.h"
#include "imu3.h" /* report同期IMUは0x30生成時に消費する (§5.13) */
#if IMU_DUMMY
#include "imu_dummy.h"
#endif
#if IMU_DUMMY_DIAG
#include "spi.h" // §1診断: sub10のhit判定用 (pico-free、副作用なし)
#endif

void probe_line(const char *s);

/* 入力状態の所有元は main.c。読みのみ。 */
extern uint8_t bcon_btn[3];
extern uint8_t bcon_kb[8]; /* HID keyboard report (所有元main.c) */
extern uint16_t bcon_lx, bcon_ly, bcon_rx, bcon_ry;
extern uint8_t bcon_mac[6]; /* 応答順 (main.cで反転済み) */
extern uint32_t bcon_usb_rumble_n; /* 所有元main.c。USB振動0x10受信累計 */
extern bool bcon_wired_imu; /* 所有元main.c。有線0x40受信flag (PLAYER_INFO bit0へ) */
extern bool bcon_imu_streaming; /* 所有元main.c。PCからT_IMU_SAMPLE実受信中のみtrue */

/* timer換算 (5ms刻み)。32bit us差分積算で64bit除算を排除しwrap-safeを維持。
 * 8ms/16ms周期ではwhileが1〜3回回るだけで除算ゼロ。 */
static uint32_t s_timer_ref_us;
static uint8_t s_timer_val;
static bool s_timer_init;

uint8_t __not_in_flash_func(usb_wired_timer_now)(void)
{
    uint32_t now_us = time_us_32();
    if (!s_timer_init) {
        s_timer_ref_us = now_us;
        s_timer_val = (uint8_t)(to_ms_since_boot(get_absolute_time()) / 5u);
        s_timer_init = true;
        return s_timer_val;
    }
    uint32_t delta = (uint32_t)(now_us - s_timer_ref_us);
    if (delta >= 250000u) {
        uint32_t steps = delta / 5000u;
        s_timer_ref_us += steps * 5000u;
        s_timer_val = (uint8_t)(s_timer_val + steps);
    } else {
        while (delta >= 5000u) {
            delta -= 5000u;
            s_timer_ref_us += 5000u;
            s_timer_val++;
        }
    }
    return s_timer_val;
}
#define USB_WIRED_REPORT_ID_INPUT 0x30u
#define USB_WIRED_INPUT_LEN 64u
#define USB_WIRED_INPUT_PAYLOAD_LEN 63u
#define USB_WIRED_REPORT_ID_REPLY 0x81u
/* キーボードIFは2番目のHIDインスタンス (config descriptorのITF_NUM_KB)。
 * report protocol の8B入力 (modifiers, consumer予約, key0..5)。 */
#define USB_WIRED_KB_INSTANCE 1u
#define USB_WIRED_KB_LEN 8u
#if IMU_DUMMY
/* Phase 0 実験: ON時のみ送信周期を上書きする (記述子は変えない)。 */
#define USB_WIRED_INPUT_INTERVAL_MS ((uint32_t)IMU_DUMMY_INTERVAL_MS)
#else
#ifndef USB_WIRED_BINTERVAL
#define USB_WIRED_BINTERVAL 8u
#endif
/* 適応型 JIT パッキング定数:
 * - 通常時 (IMU非ストリーミング): 実測のホスト回収間隔 (s_host_period_us, 1ms量子化)
 *   からリード時間 (1ms=550us / 2ms=600us / >=3ms=700us) 手前で最新姿勢を装填する。
 *   bInterval=1 で Switch (実周期8ms) へ繋いだ場合も 3周期後に 7300us 待機へ自動追従し、
 *   EPバッファ放置遅延を排除する。
 * - IMU送信中 (0x40=1 かつ T_IMU_SAMPLE受信中): 15ms以上の最小 bInterval 倍数
 *   (bInt=1->15ms / bInt=4,8->16ms) の 700us 手前で3試料を装填する。 */
#define USB_WIRED_BASE_PERIOD_US ((uint32_t)(USB_WIRED_BINTERVAL) * 1000u)
#define USB_WIRED_IMU_PERIOD_MS \
    ((((15u + (uint32_t)(USB_WIRED_BINTERVAL) - 1u) / (uint32_t)(USB_WIRED_BINTERVAL)) * (uint32_t)(USB_WIRED_BINTERVAL)))
#define USB_WIRED_JIT_IMU_US ((USB_WIRED_IMU_PERIOD_MS * 1000u) - 700u)
#endif
/* 81 01 応答の機種別 type は起動時 role 由来 (ProCon=0x03)。
 * 2wiCC の kUsbDeviceTypeProController で確認した ProCon 値が既定。 */

static bool wired_enabled;
static bool handshake_done; /* 80 04 受信で true。80 05・抜線で false に戻す。 */
static bool wired_inited;
static bool kick81_done; /* mount毎1回: Joy役の81 01先制通知済み */
static uint32_t last_input_ms;
static uint32_t s_in0_done_us;     /* 直近のIF0 IN転送完了時刻 (JIT位相ロック用) */
static bool s_in0_done_seen;
static bool s_in0_armed_fast;      /* 現在EPへ装填した転送が通常0x30か */
static bool s_in0_prev_fast;       /* 直前完了した転送が通常0x30か */
#if !IMU_DUMMY
static uint32_t s_host_period_us = USB_WIRED_BASE_PERIOD_US;
static uint32_t s_adapt_cand_us;
static uint8_t s_adapt_streak;
#endif
static usb_wired_stats_t wired_stats;

static void jit_state_reset(void)
{
    s_in0_done_seen = false;
    s_in0_armed_fast = false;
    s_in0_prev_fast = false;
#if !IMU_DUMMY
    s_host_period_us = USB_WIRED_BASE_PERIOD_US;
    s_adapt_cand_us = 0u;
    s_adapt_streak = 0u;
#endif
}

#if !IMU_DUMMY
static inline uint32_t jit_fast_wait_us(uint32_t period_us)
{
    if (period_us <= 1000u) {
        return 450u;
    }
    if (period_us <= 2000u) {
        return period_us - 600u;
    }
    return period_us - 700u;
}
#endif
/* キーボードIFの送出キュー。PC側の press→neutral が1ms以内に連続して
 * 届いても、latestのみで潰さず全遷移を順にUSBへ出す。
 * EPがbusyの間はキューに積み、readyになったtickで1件ずつ送る。 */
#define USB_WIRED_KB_QUEUE_LEN 16u
#define USB_WIRED_KB_QUEUE_MASK (USB_WIRED_KB_QUEUE_LEN - 1u)
static uint8_t kb_queue[USB_WIRED_KB_QUEUE_LEN][USB_WIRED_KB_LEN];
static uint8_t kb_q_head;
static uint8_t kb_q_tail;
static uint8_t kb_q_count;
static uint8_t kb_last[USB_WIRED_KB_LEN];
static bool kb_last_valid;
static bool kb_done_logged;

static void kb_queue_reset(void)
{
    kb_q_head = 0u;
    kb_q_tail = 0u;
    kb_q_count = 0u;
    kb_last_valid = false; /* 次tickで現在値を再投入する */
}
#if IMU_DUMMY_DIAG
/* §1診断: 最後に送信成功した0x30のtimerとIMU先頭12Bの写し。 */
static uint8_t s_diag_b13[12];
static uint8_t s_diag_timer;
static bool s_diag_has;
static uint32_t s_diag_last_ms;
#endif

void usb_wired_init(void)
{
    char imud_line[128];
    wired_enabled = false;
    handshake_done = false;
    kick81_done = false;
    last_input_ms = 0u;
    jit_state_reset();
    s_timer_init = false;
    kb_queue_reset();
#if IMU_DUMMY_DIAG
    imu_dummy_reset_state_why(imud_line, sizeof(imud_line), "init");
    probe_line(imud_line);
#elif IMU_DUMMY
    imu_dummy_reset_state();
#endif
#if IMU_DUMMY
    imu_dummy_build_info(imud_line, sizeof(imud_line));
    probe_line(imud_line);
#else
    (void)imud_line;
#endif
    (void)tud_init(BOARD_TUD_RHPORT);
    /* SOF 計数はバス生存の証拠 (ホストがフレームを回しているか)。
     * 1ms 毎に tud_sof_cb が来る。 */
    tud_sof_cb_enable(true);
    wired_inited = true;
}

void usb_wired_set_enabled(bool en)
{
    wired_enabled = en;
    if (!en) {
        handshake_done = false;
        jit_state_reset();
        kb_queue_reset();
#if IMU_DUMMY_DIAG
        {
            char imud_line[128];
            imu_dummy_reset_state_why(imud_line, sizeof(imud_line), "disable");
            probe_line(imud_line);
        }
#elif IMU_DUMMY
        imu_dummy_reset_state();
#endif
    }
}

bool usb_wired_is_enabled(void)
{
    return wired_enabled;
}

bool usb_wired_is_configured(void)
{
    return wired_inited && tud_mounted();
}

bool usb_wired_handshake_done(void)
{
    return handshake_done;
}

void usb_wired_get_stats(usb_wired_stats_t *st)
{
    if (st == NULL) {
        return;
    }
    *st = wired_stats;
}

void usb_wired_reset_poll_stats(void)
{
    wired_stats.in0_dt_min_us = 0u;
    wired_stats.in0_dt_max_us = 0u;
}

/* 有線 Input 0x30 は実機配置 (2wiCC ControllerData 互換)。
 * 12B 状態 + 36B IMU(role0以外は 0) + 15B 埋め。mac/player は使わない。
 * 戻値: IMUを実際にreportへ載せた場合true。送信失敗時のrequeue用。
 * imu3_taken はbcon_imu_take3の出力（3スロット、古い順）を受ける。 */
static bool build_input_report(uint8_t out[USB_WIRED_INPUT_LEN], uint32_t now_ms,
                               int16_t imu3_taken[IMU3_SLOTS][IMU3_AXES])
{
    usb_sub_ctx_t ctx;
    int16_t imu_taken[IMU3_AXES];
    bool imu_used = false;
    memset(&ctx, 0, sizeof(ctx));
    ctx.btn[0] = bcon_btn[0];
    ctx.btn[1] = bcon_btn[1];
    ctx.btn[2] = bcon_btn[2];
    ctx.lx = bcon_lx;
    ctx.ly = bcon_ly;
    ctx.rx = bcon_rx;
    ctx.ry = bcon_ry;
    ctx.timer = usb_wired_timer_now();
    /* role は起動時1回だけ決まる (usb_set_role)。入力 pack (ボタン・
     * 親指側選択) と 0x02 機器情報は usb_hid 側が ctx.role で適用する。 */
    ctx.role = usb_get_role();
    /* PC由来IMU (§5.13): report同期。前回0x30以降のサンプルをここで1回だけ
     * 消費し、3スロットへ載せる。有線はrole0 (ProCon) のみ載せる。role1/2は
     * 実機未確認のため従来通り36Bゼロだが、pendingは消費して遅延再生を防ぐ。
     * 無線は bt/hid.c が同じ bcon_imu_take3() を0x30生成時に呼ぶ。 */
    if (bcon_imu_take3(imu3_taken, imu_taken) &&
        usb_imu_wired_role_ok(ctx.role)) {
        int k;
        ctx.imu_valid = true;
        ctx.imu3_valid = true;
        for (k = 0; k < IMU3_AXES; k++) {
            ctx.imu[k] = imu_taken[k];
        }
        for (k = 0; k < IMU3_SLOTS; k++) {
            int j;
            for (j = 0; j < IMU3_AXES; j++) {
                ctx.imu3[k][j] = imu3_taken[k][j];
            }
        }
        imu_used = true;
    }
#if IMU_DUMMY
    /* Phase 0: ダミー生成器への時刻供給 (usb_hid.cはpico非依存のため渡す)。 */
    ctx.now_ms = now_ms;
#endif
    usb_build_30_report(&ctx, out);
    return imu_used;
}

void usb_wired_pump(void)
{
    tud_task();
}

/* 応答の遅延送出用 (2wiCC 方式)。コールバック内では積むだけにし、
 * 送信はタスク側で行う。コールバック内送信は control 転送の完了と
 * 競合しうるため。単一スロット (ホストは stop-and-wait のため十分)。 */
static uint8_t pend_resp[64];
static uint8_t pend_resp_id;
static bool pend_resp_valid;

/* ホストに再列挙させる。自己切断では tud_umount_cb が来ないため、
 * セッション状態 (hs・保留応答) をここで明示的に落とす。
 * 落とさないと未接続のままゲートが開いた幽霊状態になる。
 * 切断は 500ms (50ms ではホストが除去を認識しない実測)。
 * 稀な操作からのみ呼ぶ (約0.5秒止まる)。 */
void usb_wired_reconnect(void)
{
    handshake_done = false;
    jit_state_reset();
    kb_queue_reset();
#if IMU_DUMMY_DIAG
    {
        char imud_line[128];
        imu_dummy_reset_state_why(imud_line, sizeof(imud_line), "reconnect");
        probe_line(imud_line);
    }
#elif IMU_DUMMY
    imu_dummy_reset_state();
#endif
    pend_resp_valid = false;
    kick81_done = false;
    tud_disconnect();
    sleep_ms(500);
    tud_connect();
}

void usb_wired_disconnect(void)
{
    /* M7: 切断時はセッション状態を落とす (reconnect と同一初期化)。
     * tud_disconnect では umount が来ないため幽霊 handshake が残る。 */
    handshake_done = false;
    jit_state_reset();
    kb_queue_reset();
#if IMU_DUMMY_DIAG
    {
        char imud_line[128];
        imu_dummy_reset_state_why(imud_line, sizeof(imud_line), "disconnect");
        probe_line(imud_line);
    }
#elif IMU_DUMMY
    imu_dummy_reset_state();
#endif
    pend_resp_valid = false;
    kick81_done = false;
    tud_disconnect();
}

/* キーボードIF (HID instance 1) の全状態遷移をキューへ積む。
 * PC側の press→neutral が同じ1ms tickに届いても、latestのみで潰さない。
 * reserved/consumer byteはpc側受信値を無視し、常に0を渡す。 */
static void kb_enqueue_if_changed(void)
{
    uint8_t report[USB_WIRED_KB_LEN];
    memcpy(report, bcon_kb, sizeof(report));
    report[1] = 0u;
    if (kb_last_valid && memcmp(kb_last, report, sizeof(report)) == 0) {
        return;
    }
    memcpy(kb_last, report, sizeof(report));
    kb_last_valid = true;
    if (kb_q_count >= USB_WIRED_KB_QUEUE_LEN) {
        /* ホストが長くpollしない場合の保険。最古を捨てて最新を残す。 */
        kb_q_head = (uint8_t)((kb_q_head + 1u) & USB_WIRED_KB_QUEUE_MASK);
        kb_q_count--;
        wired_stats.kb_drop++;
    }
    memcpy(kb_queue[kb_q_tail], report, sizeof(report));
    kb_q_tail = (uint8_t)((kb_q_tail + 1u) & USB_WIRED_KB_QUEUE_MASK);
    kb_q_count++;
}

/* EPがreadyならキューの先頭を1件送る。次tickで残りを送る。 */
static void kb_send_pending(void)
{
    if (kb_q_count == 0u) {
        return;
    }
    if (!tud_hid_n_ready(USB_WIRED_KB_INSTANCE)) {
        return;
    }
    if (tud_hid_n_report(USB_WIRED_KB_INSTANCE, 0u, kb_queue[kb_q_head],
                         (uint16_t)USB_WIRED_KB_LEN)) {
        kb_q_head = (uint8_t)((kb_q_head + 1u) & USB_WIRED_KB_QUEUE_MASK);
        kb_q_count--;
        wired_stats.kb_out++;
    }
}

/* 安全停止 (NEUTRAL/timeout/unmount) 用。未送出の遷移を捨て、
 * 次のtickで現在値 (通常は全ゼロ) を送り直す。 */
void usb_wired_keyboard_reset(void)
{
    kb_queue_reset();
}

/* 0x30 送信本体を noinline で分離し、非送信イテレーションのスタック確保と
 * imu3_taken の memset を排除する。 */
static __attribute__((noinline)) void __not_in_flash_func(send_wired_input_30)(
    uint32_t now_ms, bool is_fast)
{
    uint8_t report[USB_WIRED_INPUT_LEN];
    int16_t imu3_taken[IMU3_SLOTS][IMU3_AXES];
    bool imu_used = build_input_report(report, now_ms, imu3_taken);
    if (tud_hid_report(USB_WIRED_REPORT_ID_INPUT, &report[1],
                       USB_WIRED_INPUT_PAYLOAD_LEN)) {
        last_input_ms = now_ms;
        s_in0_armed_fast = is_fast;
        wired_stats.in30++;
#if IMU_DUMMY
        imu_dummy_on_report_sent(now_ms);
#endif
#if IMU_DUMMY_DIAG
        /* §1診断: 実際に渡したバッファから写す (生成し直さない)。 */
        memcpy(s_diag_b13, &report[13], sizeof(s_diag_b13));
        s_diag_timer = report[1];
        s_diag_has = true;
#endif
    } else if (imu_used) {
        /* 送信失敗で消費したIMUを落とさない。次tickで再送する。 */
        bcon_imu_requeue3(imu3_taken);
    }
}

void __not_in_flash_func(usb_wired_task_us)(uint32_t now_us, uint32_t now_ms)
{
    tud_task();
#if IMU_DUMMY
    /* Phase 0: STEP終了の検出はgateより前で行う (hs前のstepを捨てないため)。 */
    {
        char imud_line[128];
        if (imu_dummy_poll(now_ms, imud_line, sizeof(imud_line))) {
            probe_line(imud_line);
        }
    }
#endif
#if IMU_DUMMY_DIAG
    /* §1診断: 1秒に1回、送信成功した0x30の写しを出す。 */
    if (s_diag_has && (uint32_t)(now_ms - s_diag_last_ms) >= 1000u) {
        char imud_line[128];
        s_diag_last_ms = now_ms;
        snprintf(imud_line, sizeof(imud_line),
                 "IMUD diag act=%u en=%u mode=%02X role=%u t=%02X b13=%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X",
                 imu_dummy_active() ? 1u : 0u,
                 imu_dummy_is_enabled() ? 1u : 0u,
                 (unsigned)imu_dummy_input_mode(),
                 (unsigned)usb_get_role(),
                 (unsigned)s_diag_timer,
                 (unsigned)s_diag_b13[0], (unsigned)s_diag_b13[1],
                 (unsigned)s_diag_b13[2], (unsigned)s_diag_b13[3],
                 (unsigned)s_diag_b13[4], (unsigned)s_diag_b13[5],
                 (unsigned)s_diag_b13[6], (unsigned)s_diag_b13[7],
                 (unsigned)s_diag_b13[8], (unsigned)s_diag_b13[9],
                 (unsigned)s_diag_b13[10], (unsigned)s_diag_b13[11]);
        probe_line(imud_line);
    }
#endif
    /* キーボードIFはProConの80 04ハンドシェイク・保留応答とは独立に送る
     * (標準キーボードは列挙後すぐ使える)。無線profileではHID IFが無く
     * wired_enabledもfalseのため到達しない。 */
    if (wired_enabled && wired_inited && tud_mounted()) {
        kb_enqueue_if_changed();
        kb_send_pending();
    }
    /* Joy役の81 01先制通知 (espp式kick-start)。ドックは2006/2007に
     * 80 01を送ってこない実測のため、mount直後にこちらから
     * 81 01 00<type><mac>を出し80 02を誘う。ProConは実績経路のため
     * 対象外 (usb_kick81_due が条件を固定)。mount毎1回・送信は
     * pend経路のみ (コールバック内送信禁止)。 */
    if (usb_kick81_due(usb_get_role(), wired_enabled, tud_mounted(),
                       kick81_done, pend_resp_valid)) {
        uint8_t kick81[2] = { 0x80u, 0x01u };
        int n = usb_build_81_reply(kick81, 2, pend_resp,
                                   (int)sizeof(pend_resp), bcon_mac,
                                   usb_devtype_for_role(usb_get_role()));
        if (n > 0) {
            pend_resp_id = USB_WIRED_REPORT_ID_REPLY;
            pend_resp_valid = true;
            kick81_done = true;
        }
    }
    /* 保留中の応答を先に送る (2wiCC の special first 相当)。
     * 送れなければ次 tick に持ち越す。 */
    if (pend_resp_valid) {
        if (tud_hid_ready() &&
            tud_hid_report(pend_resp_id, &pend_resp[1],
                           (uint16_t)(sizeof(pend_resp) - 1u))) {
            pend_resp_valid = false;
            s_in0_armed_fast = false;
            {
                char ul[24];
                snprintf(ul, sizeof(ul), "UTX id=%02x", pend_resp_id);
                probe_line(ul);
            }
            if (pend_resp_id == USB_WIRED_REPORT_ID_REPLY) {
                wired_stats.tx81++;
            } else {
                wired_stats.tx21++;
            }
        }
        return;
    }
    /* 80 04 完了前は0x30を送らない。 */
    if (!wired_enabled || !wired_inited || !tud_mounted() || !handshake_done) {
        return;
    }
    if (!tud_hid_ready()) {
        return;
    }
#if IMU_DUMMY
    (void)now_us;
    if ((uint32_t)(now_ms - last_input_ms) < USB_WIRED_INPUT_INTERVAL_MS) {
        return;
    }
    send_wired_input_30(now_ms, false);
#else
    {
        bool imu_pace = (bcon_wired_imu && bcon_imu_streaming);
        if (s_in0_done_seen) {
            /* tud_task()内でs_in0_done_usが更新されるため、必ずtud_task()後の現在時刻で
             * 符号付き差分比較する。適応型JITにより、ホスト実周期(PC 1/4/8ms・Switch 8ms)
             * の直前で最新姿勢を装填する。 */
            int32_t elapsed_us = (int32_t)(time_us_32() - s_in0_done_us);
            int32_t jit_us = imu_pace
                ? (int32_t)USB_WIRED_JIT_IMU_US
                : (int32_t)jit_fast_wait_us(s_host_period_us);
            if (elapsed_us < jit_us) {
                return;
            }
        }
        (void)now_us;
        send_wired_input_30(now_ms, !imu_pace);
    }
#endif
}

void usb_wired_task(uint32_t now_ms)
{
    usb_wired_task_us(time_us_32(), now_ms);
}

/* OUT EP (80 xx ハンドシェイク) の受口。usb_descriptors.c から分離。
 * 応答バイトは usb_build_81_reply() のみが作る。0 返却は「送らない」。 */
void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id,
                           hid_report_type_t report_type, uint8_t const *buffer,
                           uint16_t bufsize)
{
    uint8_t req[65];
    uint16_t req_len;
    uint8_t sub;
    int n;
    if (instance == 1u) {
        /* キーボードIFの control SET_REPORT (LED output) は受けるが
         * 状態は使わない。TinyUSB が ACK する。 */
        wired_stats.kb_set++;
        return;
    }
    if (instance != 0u) {
        return;
    }
    (void)instance;
    (void)report_type;
    if (buffer == NULL || bufsize == 0u) {
        return;
    }
    /* 受信経路の内訳 (80 xx 以外も数える。0x01 系の有無も見える)。 */
    if (report_id != 0u) {
        wired_stats.ctl_rx++;
    } else {
        wired_stats.ep_rx++;
    }
    /* OUT EP 経路は先頭 1B が生の report ID (0x80)。
     * control 経路は report_id 引数に分離される。両方受ける。 */
    if (report_id != 0u) {
        if (bufsize > (uint16_t)sizeof(req) - 1u) {
            return;
        }
        req[0] = report_id;
        memcpy(&req[1], buffer, bufsize);
        req_len = (uint16_t)(bufsize + 1u);
    } else {
        if (bufsize > (uint16_t)sizeof(req)) {
            return;
        }
        memcpy(req, buffer, bufsize);
        req_len = bufsize;
    }
    if (req_len < 2u) {
        wired_stats.short_n++;
        return;
    }
    /* bcon_mac は応答順のため反転不要。 */
    if (req[0] == 0x80u) {
        sub = req[1];
        wired_stats.rx80++;
        wired_stats.last80 = sub;
        wired_stats.hist[0] = wired_stats.hist[1];
        wired_stats.hist[1] = wired_stats.hist[2];
        wired_stats.hist[2] = wired_stats.hist[3];
        wired_stats.hist[3] = sub;
#if IMU_DUMMY_DIAG
        {
            char imud_line[128];
            snprintf(imud_line, sizeof(imud_line), "IMUD r80 cmd=%02X",
                     (unsigned)sub);
            probe_line(imud_line);
        }
#endif
        if (wired_enabled && sub == 0x04u) {
            handshake_done = true;
        } else if (wired_enabled && sub == 0x05u) {
            handshake_done = false;
            jit_state_reset();
#if IMU_DUMMY_DIAG
            {
                char imud_line[128];
                imu_dummy_reset_state_why(imud_line, sizeof(imud_line), "sub05");
                probe_line(imud_line);
            }
#elif IMU_DUMMY
            imu_dummy_reset_state();
#endif
        }
        {
            char ul[32];
            snprintf(ul, sizeof(ul), "U80 s=%02x hs=%d", sub,
                     handshake_done ? 1 : 0);
            probe_line(ul);
        }
        /* 応答は積むだけにする。送信は usb_wired_task 側で行う。 */
        n = usb_build_81_reply(req, (int)req_len, pend_resp,
                               (int)sizeof(pend_resp), bcon_mac,
                               usb_devtype_for_role(usb_get_role()));
        if (n <= 0) {
            /* 送らない: 不正入力 or 80 04 実機沈黙 (Change B。hs=true は
             * 上で立て済み)。応答は常に 64B (ID+63)。 */
            return;
        }
        pend_resp_id = USB_WIRED_REPORT_ID_REPLY;
        pend_resp_valid = true;
    } else if (req[0] == 0x01u) {
        /* 0x01 サブコマンド。
         * 注意: report ID 0x10 (振動のみ・無応答) と sub 0x10 (SPI 読出・
         * 要応答) は別物。混同して落とすと Switch が再送を繰り返す。 */
        usb_sub_ctx_t ctx;
        if (req_len < 11) {
            return;
        }
        uint8_t k;
        bool seen = false;
        sub = req[10];
        if (req_len >= 12) {
            wired_stats.subd = req[11];
        }
        wired_stats.hist01[0] = wired_stats.hist01[1];
        wired_stats.hist01[1] = wired_stats.hist01[2];
        wired_stats.hist01[2] = wired_stats.hist01[3];
        wired_stats.hist01[3] = sub;
        /* 初出順を保持する (上書きなし)。 */
        for (k = 0u; k < wired_stats.first8_n && k < 8u; k++) {
            if (wired_stats.first8[k] == sub) {
                seen = true;
                break;
            }
        }
        if (!seen && wired_stats.first8_n < 8u) {
            wired_stats.first8[wired_stats.first8_n++] = sub;
        }
        if (sub == 0x10u) {
            /* 読出番地を残す (応答内容の当否判定用)。
             * 応答自体は下の共用経路で返す (早期 return しない)。 */
            if (req_len >= 16) {
                wired_stats.spi_a =
                    (uint16_t)((uint16_t)req[11] |
                               ((uint16_t)req[12] << 8));
                wired_stats.spi_n = req[15];
                wired_stats.spi_c++;
            }
        }
        /* 0x03 mode 0x30 も full 開始合図にする。
         * 80 04 が来ないホストへの備え。 */
        if (wired_enabled && sub == 0x03u && req_len >= 12 &&
            req[11] == 0x30u) {
            handshake_done = true;
        }
        {
            char ul[40];
            uint8_t sd = (req_len >= 12u) ? req[11] : 0u;
            snprintf(ul, sizeof(ul), "U01 s=%02x d=%02x hs=%d", sub, sd,
                     handshake_done ? 1 : 0);
            probe_line(ul);
        }
        if (sub == 0x30u && req_len >= 12) {
            /* 格納は usb_hid 側 (host-testable。wired_loop が feed で流す)。 */
            usb_wired_player_save(req[11]);
        }
        /* 有線0x40 IMU有効化の観測 (応答は変えない。PLAYER_INFO bit0へ)。 */
        if (sub == 0x40u && req_len >= 12) {
            bcon_wired_imu = (req[11] != 0u);
        }
#if IMU_DUMMY
        /* Phase 0: 0x40/0x03/0x41/0x11の観測 (応答バイトは変えない)。 */
        {
            char imud_line[128];
            if (imu_dummy_note_subcmd(req, req_len, imud_line, sizeof(imud_line))) {
                probe_line(imud_line);
            }
        }
#endif
        ctx.btn[0] = bcon_btn[0];
        ctx.btn[1] = bcon_btn[1];
        ctx.btn[2] = bcon_btn[2];
        ctx.lx = bcon_lx;
        ctx.ly = bcon_ly;
        ctx.rx = bcon_rx;
        ctx.ry = bcon_ry;
        ctx.timer = usb_wired_timer_now();
        memcpy(ctx.mac, bcon_mac, 6);
        ctx.player = usb_wired_player_get();
        ctx.role = usb_get_role();
        n = usb_build_21_reply(req, (int)req_len, pend_resp,
                               (int)sizeof(pend_resp), &ctx);
#if IMU_DUMMY_DIAG
        /* §1診断: 0x10のaddr(4B LEそのまま)・size・表hit・応答有無。
         * hitはspi_find(u16)直接呼出し (副作用なし)。FW内部addrはu16のため
         * 下位2Bで検索する。hitはFW内部検索結果であり、上位非0(upper_nonzero)
         * の場合は要求全体に一致と判定しないこと。
         * replyは応答生成の有無 (tud_hid_report成功ではない)。 */
        if (sub == 0x10u) {
            char imud_line[128];
            uint32_t a32 = 0u;
            uint8_t want = 0u;
            int hit = 0;
            if (req_len >= 12u) {
                a32 |= (uint32_t)req[11];
            }
            if (req_len >= 13u) {
                a32 |= (uint32_t)req[12] << 8;
            }
            if (req_len >= 14u) {
                a32 |= (uint32_t)req[13] << 16;
            }
            if (req_len >= 15u) {
                a32 |= (uint32_t)req[14] << 24;
            }
            if (req_len >= 16u) {
                want = req[15];
            }
            if (spi_find((uint16_t)(a32 & 0xFFFFu)) != NULL) {
                hit = 1;
            }
            snprintf(imud_line, sizeof(imud_line),
                     "IMUD sub10 addr=%08lX size=%02X hit=%u reply=%u upper_nonzero=%u",
                     (unsigned long)a32, (unsigned)want, (unsigned)hit,
                     (n > 0) ? 1u : 0u, (a32 >> 16) != 0u ? 1u : 0u);
            probe_line(imud_line);
        }
#endif
        if (n <= 0) {
            return;
        }
        pend_resp_id = 0x21u;
        pend_resp_valid = true;
    } else if (req[0] == 0x10u) {
        /* 振動のみ (Step 2: ACK＋破棄し計数のみ。v1はPCへ転送しない)。
         * TinyUSBがACKするためここでは何も返さない。STATUS bit7の源。 */
        bcon_usb_rumble_n++;
    } else {
        /* 0x80/0x01/0x10 以外は応答なし。未知 ID は計数だけ残す。 */
        wired_stats.unk_id = req[0];
        wired_stats.unk_len = (uint8_t)(req_len > 255 ? 255 : req_len);
        wired_stats.unk_n++;
    }
}

/* IN転送完了:
 * - instance 0 (ProCon): JITパッキング用にホストのポーリング完了時刻を記録。
 * - instance 1 (Keyboard): ホストがIF1をポーリングした証拠を計数。 */
void __not_in_flash_func(tud_hid_report_complete_cb)(uint8_t instance,
                                                     uint8_t const *report,
                                                     uint16_t len)
{
    (void)report;
    (void)len;
    if (instance == 0u) {
        uint32_t now_us = time_us_32();
        bool this_fast = s_in0_armed_fast;
        if (s_in0_done_seen) {
            uint32_t dt = (uint32_t)(now_us - s_in0_done_us);
            wired_stats.in0_dt_last_us = dt;
            if (wired_stats.in0_dt_min_us == 0u || dt < wired_stats.in0_dt_min_us) {
                wired_stats.in0_dt_min_us = dt;
            }
            if (dt > wired_stats.in0_dt_max_us) {
                wired_stats.in0_dt_max_us = dt;
            }
#if !IMU_DUMMY
            /* 連続する通常0x30完了間隔からホスト実周期(1ms格子)を学習する。
             * 速くなった場合は即追従、遅くなった場合は3連続一致で確定(一時ストール除外)。 */
            if (this_fast && s_in0_prev_fast && dt >= 800u && dt <= 17000u) {
                uint32_t q_us = ((dt + 500u) / 1000u) * 1000u;
                uint32_t err = (dt >= q_us) ? (dt - q_us) : (q_us - dt);
                if (err <= 250u) {
                    if (q_us < USB_WIRED_BASE_PERIOD_US) {
                        q_us = USB_WIRED_BASE_PERIOD_US;
                    } else if (q_us > 16000u) {
                        q_us = 16000u;
                    }
                    if (q_us < s_host_period_us) {
                        s_host_period_us = q_us;
                        s_adapt_cand_us = 0u;
                        s_adapt_streak = 0u;
                    } else if (q_us > s_host_period_us) {
                        if (q_us == s_adapt_cand_us) {
                            s_adapt_streak++;
                            if (s_adapt_streak >= 3u) {
                                s_host_period_us = q_us;
                                s_adapt_streak = 0u;
                            }
                        } else {
                            s_adapt_cand_us = q_us;
                            s_adapt_streak = 1u;
                        }
                    } else {
                        s_adapt_cand_us = 0u;
                        s_adapt_streak = 0u;
                    }
                }
            }
#endif
        }
        wired_stats.in0_done_n++;
        s_in0_done_us = now_us;
        s_in0_done_seen = true;
        s_in0_prev_fast = this_fast;
        return;
    }
    if (instance != USB_WIRED_KB_INSTANCE) {
        return;
    }
    wired_stats.kb_done++;
    if (!kb_done_logged) {
        kb_done_logged = true;
        probe_line("KEYBOARD IN done");
    }
}

/* ホストが SET_PROTOCOL を送った場合の観測 (0=boot / 1=report)。
 * キーボードIFは report protocol で列挙するが、ホストの選択を残す。 */
void tud_hid_set_protocol_cb(uint8_t instance, uint8_t protocol)
{
    if (instance != USB_WIRED_KB_INSTANCE) {
        return;
    }
    wired_stats.kb_proto = protocol;
    wired_stats.kb_proto_seen = true;
    {
        char l[24];
        snprintf(l, sizeof(l), "KBP proto=%u", (unsigned)protocol);
        probe_line(l);
    }
}

/* 装着で計数。tud_mounted() が立つ直前の bus reset/configure 由来。 */
void tud_mount_cb(void)
{
    wired_stats.mount++;
    kb_queue_reset(); /* mount後の初回は現在値を送る */
    probe_line("MMOUNT");
}

/* 抜線で handshake を落とす。次セッションは 80 04 からやり直し。
 * 送信ゲートが閉じるため古い入力は出ない (unmount中立化)。
 * 共有u32の陳腐化は timeout-neutral が扱う。 */
void tud_umount_cb(void)
{
    wired_stats.unmount++;
    handshake_done = false;
    jit_state_reset();
#if IMU_DUMMY_DIAG
    {
        char imud_line[128];
        imu_dummy_reset_state_why(imud_line, sizeof(imud_line), "umount");
        probe_line(imud_line);
    }
#elif IMU_DUMMY
    imu_dummy_reset_state();
#endif
    kick81_done = false;
    kb_queue_reset();
    probe_line("UUMOUNT");
}

/* SOF 到達 = ホストがバスにフレームを流している (列挙前でも進む)。
 * サスペンド中は止まる。いずれも TinyUSB の weak 既定の上書き。 */
void tud_sof_cb(uint32_t frame_count)
{
    (void)frame_count;
    wired_stats.sof++;
}

void tud_suspend_cb(bool remote_wakeup_en)
{
    (void)remote_wakeup_en;
    wired_stats.susp++;
}

void tud_resume_cb(void)
{
    wired_stats.resm++;
}
