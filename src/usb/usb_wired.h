#ifndef BCON_USB_WIRED_H
#define BCON_USB_WIRED_H

/* 移植元: pico-wakecon src/usb_wired.h/c (状態機・統計は同一)。
 * 有線 Pro Controller の TinyUSB glue 公開 IF (有効化・状態・タスク)。
 * 変更点: 入力状態の所有元が main.c の bcon_* (hid/linkのprobe_*ではない)。
 * BTstack依存は持たない (tusb.h と btstack.h の衝突回避)。 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void usb_wired_init(void);
void usb_wired_task(uint32_t now_ms);
/* マイクロ秒精度・JITパック対応のイベント駆動タスク (wired_loop用)。 */
void usb_wired_task_us(uint32_t now_us, uint32_t now_ms);
/* TinyUSB のポンプ単体。BTstack のタイマ外から呼ぶための窓口。 */
void usb_wired_pump(void);
/* ホストに再列挙させる (pull-up の off/on)。 */
void usb_wired_reconnect(void);
/* USB デバイスを外す (給電は続く)。 */
void usb_wired_disconnect(void);
void usb_wired_set_enabled(bool en);
bool usb_wired_is_enabled(void);
/* 0x30/0x21 の timer バイト換算 (5ms刻み、gyro-mini実機で受理確認)。
 * 実体は usb_wired.c。 */
uint8_t usb_wired_timer_now(void);
bool usb_wired_is_configured(void);

bool usb_wired_handshake_done(void);

/* キーボード送出キューを破棄し、次tickで現在値を送り直す。
 * NEUTRAL/timeout-neutral/unmount の安全停止からCore0で呼ぶ。 */
void usb_wired_keyboard_reset(void);

/* USB バス側の診断計数。列挙〜応答のどこで止まるかを見る。
 * mount/unmount はホストの bus reset/configure 由来。rx80/last80/tx81 は
 * 80 xx 受信と 81 応答。in30 は入力レポート送出。 */
typedef struct {
    uint32_t mount;
    uint32_t unmount;
    uint32_t rx80;
    uint8_t last80;
    uint32_t tx81;
    uint32_t in30;
    /* バス生存の証拠。sof はホストの 1ms フレーム数 (0 のままなら電気的に無音)。
     * susp/rsm はホストのサスペンド/レジューム。 */
    uint32_t sof;
    uint32_t susp;
    uint32_t resm;
    /* ホスト→デバイス受信の経路内訳。ep_rx=OUT EP 経路、
     * ctl_rx=control 経路。hist は直近 4 件の 80 sub、hist01 は直近 4 件の
     * 01 sub ([3] が最新)。tx21 は 0x21 応答の送出数。 */
    uint32_t ep_rx;
    uint32_t ctl_rx;
    uint8_t hist[4];
    uint8_t hist01[4];
    uint32_t tx21;
    /* 未知レポート ID の最終値・長さ・回数。 */
    uint8_t unk_id;
    uint8_t unk_len;
    uint32_t unk_n;
    /* 0x01 サブコマンドの初出順 (重複なし、最大8件で打切り)。 */
    uint8_t first8[8];
    uint8_t first8_n;
    /* 直近の 0x10 SPI 読出の番地・長さ・回数。 */
    uint16_t spi_a;
    uint8_t spi_n;
    uint16_t spi_c;
    /* 直近の 0x01 要求のデータバイト (sub の次。種別・モード等の判別用)。 */
    uint8_t subd;
    /* 2B 未満の短い受信の回数。 */
    uint16_t short_n;
    /* キーボードIF (HID instance 1) の入力レポート送出数。末尾追加。 */
    uint32_t kb_out;
    /* キーボードIFの完了・制御観測 (末尾追加)。
     * kb_done: IN転送完了数 (ホストが実際にポーリングした証拠)
     * kb_set: control SET_REPORT (LED等) の受信数
     * kb_proto: SET_PROTOCOL の値 (0=boot/1=report) */
    uint32_t kb_done;
    uint32_t kb_set;
    uint8_t kb_proto;
    bool kb_proto_seen;
    /* キュー満杯で捨てた遷移数 (末尾追加)。 */
    uint32_t kb_drop;
    /* IF0 (ProCon) IN 転送完了のポーリング間隔実測 (末尾追加)。 */
    uint32_t in0_done_n;
    uint32_t in0_dt_min_us;
    uint32_t in0_dt_max_us;
    uint32_t in0_dt_last_us;
} usb_wired_stats_t;
void usb_wired_get_stats(usb_wired_stats_t *st);
void usb_wired_reset_poll_stats(void);

#ifdef __cplusplus
}
#endif

#endif
