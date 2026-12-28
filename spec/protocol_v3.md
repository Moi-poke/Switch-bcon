# PC ⇄ Pico バイナリプロトコル仕様書 (v4 / PROTO_VER=4)

**プロジェクト:** switch-bcon（新規作成。旧 pokecon v2・wakecon ASCII と非互換）
**対象経路:** PC →(UART)→ Pico 2 W →(USB-HID / Classic BT)→ Switch 1
**対象外:** Switch 2 BLE入力エミュレーション（将来課題）
**設計目標:** 最速（変換＋UART＋ファーム ≈ 2ms級）／高信頼（SYNC＋CRC8＋スライディング再同期）／公式プロコン認識

## 改訂履歴

| Ver | 日付 | 変更内容 |
|-----|------|---------|
| 3.0 | 2026-09-13 | 初版（本リポジトリ）。STATE=ボタンu32-LE（VIIPER順）LEN8・HAT廃止／CONFIG面 0x30-0x35 新設／RUMBLE 0x22 予約／STATUS 7B・HELLO_ACK 4B維持／USBは任天堂写し・bInterval 8 |
| 4.0 | 2026-09-18 | RUMBLE送出開始（0x22 sending）・PLAYER_INFO新設（0x23）・PROTO_VER=4・RESULT DOWNGRADED廃止 |
| 4.1 | 2026-09-19 | EMULATE_MODE新設（0x38）・Joy mapping・FW_MINOR=2・PROTO_VER=4維持 |
| 4.2 | 2026-09-24 | PLAYER_INFO flags bit2=cap_saved追加（probe_cap_valid写し）・PROTO_VER=4・LEN=2・FW_MINOR据置（2のまま。新規フレームなし・意味拡張のみのため版上げ不要） |
| 4.3 | 2026-09-24 | COLOR_GET新設（0x39・PC→Pico・LEN0）・COLOR_INFO新設（0x3A・Pico→PC・LEN12）・PROTO_VER=4維持・FW_MINOR=3 |
| 4.4 | 2026-10-01 | T_RECONNECT新設（0x3B・PC→Pico・LEN0）。Switchが拒否して待機状態に入ったPicoを明示的に起こす（実コントローラーのボタン押下相当）。PROTO_VER=4維持・FW_MINOR=4 |
| 4.5 | 2026-10-05 | PC→Pico SEQ欠番の再同期を新設（無通信1000msでセッション境界とみなし基準を捨てる・起動時selftestの合成SEQも捨てる）。PC再接続のたびに出ていた偽 `ERRCODE=0x03` を解消。フレーム・フィールド不変・意味の明確化のみのため PROTO_VER=4維持・FW_MINOR据置（4.2前例） |
| 4.7 | 2026-10-08 | 無線時USB-CDC輸送を追加（§2.1・§5.12。PC→Pico・Pico→PCともv3 frame・UARTと同一形式）。単一UF2で実行時profile選択（有線=HID-only・無線=CDC-only。起動時確定・reboot適用）。無線起動時はPico USBがPC専用CDCになりシリアル変換器なしで制御可。有線起動は従来通りHID-only（Switch接続用）。フレーム・フィールド不変のため PROTO_VER=4維持・FW_MINOR据置（4.2/4.5/4.6前例） |
| 4.8 | 2026-10-17 | IMU_SAMPLE新設（0x04・PC→Pico・LEN=12・§5.13）。PC側生成のIMU生値（6xint16-LE）を200Hzで転送し、USB 0x30のIMU 36Bへ反映する。gyro-mini実機で受理確認（USB 0x30周期15ms・timer 5ms刻み・静止1g=0x1000・§12更新）。PROTO_VER=4維持・FW_MINOR=5 |
| 4.9 | 2026-10-22 | 無線(BT) 0x30へIMU 36B（0x40有効時。50B=A1 30+12B+36B）。無線時はUSB-CDCでIMU_SAMPLEを受ける。BT 0x30はIMU有効時15ms・timer 5ms刻み、無効時7ms。0x41感度はUSBと共有。100ms gyro→0をbcon_imu3にも適用。role2(Joy-R)の0x30 IMUはRx(180°)=Y/Z反転（実機で平坦時Z=−1gを確認）。PC側[IMU]軸変換は恒等が前提（90°を重ねるとrole0まで回る）。有線0x30のIMUはrole0のみ（role1/2は36Bゼロ）。PROTO_VER=4維持・FW_MINOR=12。 |
| 4.10 | 2026-10-29 | 無線profileのUSBをdata+logの2 CDC（itf0/1=data、itf2/3=log）へ拡張し、無線profileのUSB IDを `2E8A:000A`（"Raspberry Pi"/"switch-bcon CDC"/基板固有シリアル）へ変更。有線HID記述子（41B/203B・`057E:2009`）はバイト不変。無線USBはBTstack初期化の後・run loopの前に初期化し、`link_apply_wired_mode(false)`では外さない（先に`tud_init`するとBT初期化のブロック中に`tud_task`が止まり、ホストが列挙を諦めてCOMポートが出ない実測への対策）。logは`probe_line`のASCII写しで非ブロッキング。フレーム不変・PROTO_VER=4維持・FW_MINOR=12据置 |
| 4.11 | 2026-10-30 | 文書同期: PLAYER_INFO flags bit3-7（0x41感度レンジ/受信済み）と §12.3 Joy SPI応答のUSB/BT差を実装に一致させた。フレーム・PROTO_VER不変・FW_MINOR=12。 |
| 4.12 | 2026-11-04 | KEYBOARD新設（0x3C・PC→Pico・LEN=8）。HID boot keyboard report（modifiers 1B＋reserved 1B＋keycode 6B）を全状態で受け、有線USB profileの2番目のHID IF（boot keyboard・IN `0x82`・8B・`bInterval 8`）へ変化時のみ送出する。有線USB configは純正ProCon IF（41B分・バイト不変）＋keyboard IF 25B＝66B。無線（CDC）profileではフレームを受理・保持するが送出先のHID IFが無いため出力しない。NEUTRALとtimeout-neutralはキーボードも解放する。PROTO_VER=4維持・FW_MINOR=13。 |
| 4.13 | 2026-11-15 | KEYBOARDのSwitch互換修正。有線IF1を boot keyboard（subclass/protocol 1）から **report protocol（subclass/protocol 0）の HID keyboard** へ変更し、report descriptorを HID-Project BootKeyboard 互換の69B（consumer予約1B＋LED 8bit出力＋key usage 0x00-0xE7）へ差し替える。`GET_REPORT`(input) は現在の8Bを返し、control `SET_REPORT`(LED) は受けてACKする（OUT EPは追加しない）。config 66B・IF0 ProConバイト不変。FW_MINOR=14。 |
| 4.14 | 2026-11-15 | KEYBOARDの取りこぼし対策。press→neutralが同一1ms tickに到着してもlatestのみで潰さないよう、有線USBのキーボード送出を16件FIFOへ変更（EP readyごとに1件送信、満杯時は最古を捨てて `kbdrop` に計数）。NEUTRAL/timeout-neutral/unmountでは未送出キューを破棄し、現在値（通常は全ゼロ）を再送する。フレーム・IF/config不変。FW_MINOR=15。 |
| 4.15 | 2026-11-21 | CONTROLLER_INFO（0x24、LEN=1）を STATUS に付随して送出。起動時に適用した種別を返し、再起動待ちの保存値とは区別する。既存 STATUS / PLAYER_INFO は不変、PROTO_VER=4、FW_MINOR=16。 |
| 4.16 | 2026-11-21 | UART探索後のBAUD_SET判定を起動時の内部値ではなく実速度に統一。起動時1Mbpsから115200bpsへ探索確定すると、1Mbps要求を変更不要として捨てていた問題を修正。フレーム・PROTO_VER=4不変、FW_MINOR=17。 |
| 4.17 | 2026-11-22 | WIRED_MODEの正常受付時に即時STATUS ACKを追加。周期STATUS直後の変更で、再起動が先に起きてPCが失敗と誤認する問題を修正。フレーム・PROTO_VER=4不変、FW_MINOR=18。 |
| 4.18 | 2026-12-01 | IMU_SAMPLEを0x30 report同期で一回消費する。3件は順序維持、3件未満は不足gyroを0補完、4件以上は古いgyroをslot0へ合計し最新2件をslot1/2へ保持する。新着なしのgyro再生と100ms超の未消費動作再生を防止。フレーム形状不変のため PROTO_VER=4・FW_MINOR=18据置。 |
| 4.19 | 2026-12-28 | 有線・無線のイベント駆動ループ化、有線適応型JIT 0x30パッキング、UART0/1非ブロッキングTXリング、無線full mode定期15ms統一＋IMU非ストリーミング時の即時送信（`time_us_32()` 3msガード＋`s_input_dirty`リトライ）、共有単調5msタイマ `switch_timer_t`、IMU 36B直接パック（`usb_pack_imu36`）。フレーム形状不変・PROTO_VER=4維持・FW_MINOR=19。 |

> フィールド追加・意味変更時は必ず本表と `PROTO_VER` を更新する。

## 1. 設計原則

1. 固定長バイナリ。既知型は正確長を強制し定数時間パース。
2. SYNC（0xAB）＋CRC-8/SMBUS＋スライディング再同期（失敗時は先頭1B前進）。
3. 全状態送信。1フレーム欠落は次フレームで完全復帰。
4. 線路ボタンは輸送非依存の論理u32。USB順／BLE順／Classic順の差はPico側pack関数で吸収。
5. 双方向・方向独立SEQ（PC→Pico と Pico→PC は別カウンタ、mod256）。
6. UARTはバイナリ専用。ASCIIコマンドは存在しない。

## 2. 物理層

| 項目 | 値 | 備考 |
|------|-----|------|
| ボーレート | 既定 1Mbps（2Mbps可） | 8N1、フロー制御なし既定 |
| ピン | 既定 GP4/5（UART1）。ビルド時GP0/1選択可 | ジャンパ検出は将来 |
| 変換チップ | FTDI推奨・latency timer 1ms。CH340は1Mbps以下推奨 | — |
| バイトオーダ | リトルエンディアン | u16/u32に適用 |

帯域：STATE=13B（SYNC込）。1kHz送信で約13KB/s（リンク使用率約13%）。

## 2.1 USB-CDC輸送（無線時。単一UF2・実行時profile選択）

無線起動時はPicoのUSBがSwitch用途で空くため、同コネクタをPC→Picoのv3シリアル
入力に使う（シリアル変換器が不要になる）。frame形式・CRC・SEQ規則はUARTと同一
（§3-§9をそのまま適用。`parser_feed_buf` が輸送非依存の共有pump）。
相違点のみここに定義する：

* USB構成はprofile排他：有線=HID composite（§12・ProCon IF＋keyboard IF・
  Switch接続用）、無線=CDC-only（PC専用）。単一UF2で起動時に選択（tud_init前に確定・
  切替はWIRED_MODEと同型のreboot適用）。無線USBはSwitchには挿さないこと。
* 無線profileのUSB初期化はBTstack初期化（`hci_power_control(HCI_POWER_ON)`）の
  後・run loopの前に行う。BT初期化は数秒ブロックし、その間に`tud_task`を回せないと
  ホストがSETUPを再送せず列挙を諦めてCOMポートが現れない（2026-10-30 実測）。
  無線CDC profileでは`link_apply_wired_mode(false)`でもUSBを外さない
  （HIDを列挙していないため二重認識にならない）。
* 無線profileのUSB IDは `2E8A:000A`（Raspberry Pi）、製品名 `switch-bcon CDC`、
  シリアルは基板unique ID由来（`BCON`+8hex）。有線HIDは従来の `057E:2009` /
  `Pro Controller` / `000000000001` のまま（バイト不変）。同一PCで有線HIDと
  無線CDCが同じUSBインスタンスIDになるとWindowsのドライバキャッシュが衝突し
  COMポートが出ないため、無線profileは別IDにする。
* 無線profileはCDCを2系統持つ：interface 0/1 = data（v3 frame。§3-§9そのまま）、
  interface 2/3 = log（`probe_line`/BCON行のASCII写し。v3 frameではない）。
  logは非ブロッキングで、満杯時は行単位で破棄する（取りこぼしあり）。
  PCはdata側ポートをプロトコルに使う。識別はPINGにPONGを返す側がdata
  （log側は1HzのBCON行を流すだけで応答しない）。
* baudの概念なし。baud hunt（§5.11の2連続確定・inbox purge）・`BAUD_SET` の
  rate合意・BREAK再探索はUART路専用。CDC路は接続次第で単発実行する（retryは
  不要だがhostが繰り返すことは許す）。
* DTR/RTSは無視する（接続判定はenumerate済みのみ）。data路はバイナリ専用。
* `BAUD_SET` をCDC経由で受けた場合はUART rateのみ切り替え、ACK（STATUS）は
  要求元（CDC）へ返す。拒否しない。`store_baud` 保存はUART確定路のみが行う。
* 調停：単一parser feed原則（同時刻に一輸送だけ投入）。輸送切替時およびCDC路
  1000ms無通信境界ではCDC路statsへ `link_stats_seq_resync`（UART路不変）。
  同一frameの二重投入（UART＋CDC）は設計違反としてSEQ欠番1件に数える
 （STATE payloadは全状態再送のため後勝ちで安全）。
* 応答輸送：要求の来た輸送にだけ返す（dual送出禁止）。Pico→PC方向SEQは輸送別
  カウンタ（UART既存・CDC新規）。周期STATUS（`auto_status` 1Hz）はCDC接続中は
  CDCへ、そうでなくUART確定中はUARTへ送る。

## 3. フレーム構造

合計 = `N + 5`（`N`=ペイロード長、上限32）。

```
Offset  Field    Size  説明
  0     SYNC      1    固定 0xAB
  1     TYPE      1    種別（第4章）
  2     LEN       1    ペイロード長（既知型は正確長を強制）
  3     PAYLOAD   N    TYPE依存（第5章）
 3+N    SEQ       1    方向独立・mod256（送信ごとに +1）
 4+N    CRC8      1    CRC-8/SMBUS、対象 TYPE..SEQ（SYNC除外）
```

* SYNCはペイロード中にも出現し得る。最終判定は必ずCRC。
* 既知型のLEN不一致は破棄＋先頭1B前進。未知型は32B上限で可変スキップ（前方互換）。
* SEQ欠番はmod256で検出。`expect=(last+1)&0xFF`。不一致は欠落イベントとして1加算（欠落数ではない）。初回フレームは計数しない。
* PC→Pico方向の「初回」はセッション単位。PCは接続ごとにSEQを0から振り直すため、Picoは有効frameの無受信が `SEQ_RESYNC_IDLE_MS`（1000ms、`src/main.c`）続いたら基準を捨て（`link_stats_seq_resync()`、`src/proto/protocol.c`）、次の有効frameを新しい初回として扱う。起動時selftestの合成SEQ（0x10-0x12）も同様に捨てる。`ERR_DROP` 累計は保持し、残っていた `ERRCODE=0x03` だけを0へ戻す。
* 代償: 1000ms以上の無通信直後の1フレームが欠けても欠番として数えない（直前の基準が無いため）。セッション中の200ms級の途切れでは検出は残る。

## 4. フレーム種別

| TYPE | 名称 | 方向 | LEN | 用途 |
|------|------|------|-----|------|
| 0x01 | STATE | PC→Pico | 8 | 全状態（ホットパス） |
| 0x02 | NEUTRAL | PC→Pico | 0 | 全入力解放（安全停止） |
| 0x03 | PING | PC→Pico | 0 | 生存確認／RTT |
| 0x04 | IMU_SAMPLE | PC→Pico | 12 | IMU生値6xint16-LE（§5.13） |
| 0x10 | HELLO | PC→Pico | 2 | 版通知・FLAGS |
| 0x11 | HELLO_ACK | Pico→PC | 4 | 版応答・RESULT |
| 0x20 | STATUS | Pico→PC | 7 | 状態・統計・errcode |
| 0x21 | PONG | Pico→PC | 1 | PING自身seqをエコー |
| 0x22 | RUMBLE | Pico→PC | 2 | 振動振幅（変化時のみ送出） |
| 0x23 | PLAYER_INFO | Pico→PC | 2 | プレイヤーランプ＋IMU/振動フラグ（変化時・STATUS_REQ付随） |
| 0x24 | CONTROLLER_INFO | Pico→PC | 1 | 起動時に適用した種別（STATUS 付随） |
| 0x30 | CAPTURE_START | PC→Pico | 1 | wake取込開始・秒数1-60 |
| 0x31 | BEACON_START | PC→Pico | 0 | wake再生（約1.5s） |
| 0x32 | COLOR_SET | PC→Pico | 12 | 本体色RGB×4 |
| 0x33 | KEY_DELETE | PC→Pico | 0 | Classicリンク鍵全削除 |
| 0x34 | WIRED_MODE | PC→Pico | 1 | 0=無線・1=有線（Flash保存） |
| 0x35 | STATUS_REQ | PC→Pico | 0 | STATUS即時返送要求 |
| 0x36 | BAUD_SET | PC→Pico | 1 | rate index（B §3・合意切替） |
| 0x37 | BOOTSEL | PC→Pico | 1 | 開発用：magic 0x5AでUSB BOOTSEL再起動 |
| 0x38 | EMULATE_MODE | PC→Pico | 1 | role選択（0=ProCon・1=JoyL・2=JoyR、Flash保存） |
| 0x39 | COLOR_GET | PC→Pico | 0 | 色読出要求（RAM先頭12BをCOLOR_INFOで返送） |
| 0x3A | COLOR_INFO | Pico→PC | 12 | 色応答（RGB×4。本体・ボタン・左・右） |
| 0x3B | RECONNECT | PC→Pico | 0 | 待機状態の明示解除（能動再接続を再開させる） |
| 0x3C | KEYBOARD | PC→Pico | 8 | HID keyboard全状態（modifiers＋consumer予約＋key×6。§5.14） |

## 5. ペイロード定義

### 5.1 STATE (LEN=8 / LEN=12)

```
Off  Field  Size  説明
 0   BTN     4    u32-LE（VIIPER互換ビット順、下表）。22bit使用・残り予約0
 4   LX      1    0-255・0x80中央
 5   LY      1    同上（Y反転はPC側で単一定義）
 6   RX      1    同上
 7   RY      1    同上
```

BTNビット（1=押下）：

| bit | ボタン | bit | ボタン |
|-----|--------|-----|--------|
| 0 | B | 12 | L |
| 1 | A | 13 | ZL |
| 2 | Y | 14 | Minus(-) |
| 3 | X | 15 | L押込 |
| 4 | R | 16 | Home |
| 5 | ZR | 17 | Capture |
| 6 | Plus(+) | 18 | GR（Switch 2、Switch 1では無視） |
| 7 | R押込 | 19 | GL（同上） |
| 8 | Down | 20 | C（同上） |
| 9 | Right | 21 | Headset（同上） |
| 10 | Left | 22-31 | 予約（0固定） |
| 11 | Up | | |

* 十字キーはボタン（斜めは2bit同時）。HATフィールドなし。
* 予約bitは0固定で送信。受信側は予約bitを無視する（将来拡張のため拒否しない）。
* スティックY反転・12bit化等の座標変換はPC送信ラッパ1箇所に集約。Picoは8bit値をそのまま保持し、輸送pack時に12bit化する。

LEN=12形式（12bitスティック拡張）：BTN 4BはLEN=8と同一。続く8BがLX・LY・RX・RYの
u16LE（0-4095、中央0x0800）。Picoは12bit域で保持し、Y反転（4096-Y・4095 clamp）は
pack時にLEN=8と同一式で適用する。LEN=8受信値は取込時に<<4して12bit化するため、
0x80は0x800と等価。parser/dispatchは8/12のみ受理し、他のLENはERR_BAD_LEN。

### 5.2 NEUTRAL (LEN=0)

BTN=0・全スティック0x80を即時適用。STATE全中立と等価の短縮形。

### 5.3 PING (LEN=0) / PONG (LEN=1)

PONG payload = 受信PINGのヘッダSEQをエコー（RTT対応を一意に）。

### 5.4 HELLO (LEN=2) / HELLO_ACK (LEN=4)

HELLO：`[0]=PROTO_VER（要求版=4)、[1]=FLAGS（bit0=STATUS自動送信要求、他予約0）`。
HELLO_ACK：`[0]=採用版、[1]=FW_MAJOR、[2]=FW_MINOR、[3]=RESULT`。
RESULT：`0x00 OK／0x02 UNSUPPORTED（互換なし・中立維持・STATE拒否）`。
Picoはv4のみ話す。HELLO前のSTATUS自動送信はしない。FLAGS bit0指定時のみ1Hz周期送信。

### 5.5 STATUS (LEN=7)

```
Off  Field        Size  説明
  0   STATE_FLAGS   1    bit0 USB mounted／bit1 Switch ready／bit2 timeout-neutral中
                         bit3 WDT recovered／bit4 UART overrun／bit5 wired mode／bit6 BT connected
                         bit7 RUMBLE受信あり (前回STATUS以降にSwitch振動出力を受信)
 1   LAST_SEQ      1    直近受理PC→Pico seq
 2   ERR_CRC       2    CRC/形式リジェクト累計（u16 LE、飽和）
 4   ERR_DROP      2    SEQ欠番イベント累計（mod256、飽和）
 6   ERRCODE       1    直近エラー理由（0=正常。下表）
```

ERRCODE：`0x00 正常／0x01 LEN不正／0x02 CRC不一致／0x03 SEQ欠番／0x04 UNSUPPORTED版／0x05 UART overrun／0x06 parser overflow／0x10-0x1F CONFIG拒否（0x10+TYPE下位）`。
周期送信時のerrcodeは直近エラーを保持（正常復帰後に0へ戻す）。

### 5.6 CONFIG（0x30-0x38）

* CAPTURE_START：`[0]=秒数1-60`。範囲外は拒否（ERRCODE 0x10）。
* BEACON_START：LEN0。未保存時は拒否（0x11）。
* COLOR_SET：`[0..11]=RGB×4（本体・ボタン・左・右）`。有線中は再列挙して読み直させる。
* KEY_DELETE：LEN0。Classic鍵全削除（Switch側登録解除も要案内）。
* WIRED_MODE：`[0]=0/1`。範囲外拒否（0x14）。Flash保存・起動時復元。
  切替は再起動で適用する (CYW43/BTstackの有無が起動時確定のため。
  受理後約500msで自発再起動する)。有線起動では無線一式を上げない
  (CYW43給電中はSwitch 2ドックがUSB列挙しない実測のため)。
  正常受付時は再起動前に同じ輸送へ即時 STATUS ACK を返す（FW 0.18 以降）。
  同じ方式の再指定にも応答し、周期 STATUS を待たない。
  取込・再生 (CAPTURE/BEACON) は無線起動でのみ有効。有線中の要求は
  ERRCODE `0x10`/`0x11` で拒否する (先にWIRED_MODE=0＋再起動が必要)。
* STATUS_REQ：LEN0。即時STATUS返送（errcode=0x00）。
* BAUD_SET：`[0]=rate index`。範囲外は拒否（0x16）。受理後は旧rateでSTATUS ACK→guard後に合意切替。
* BOOTSEL：`[0]=0x5A`（magic）。開発用・単独UART運用のためのUSB BOOTSEL再起動。
  不正値は拒否（0x17）。受理後は旧rateでSTATUS ACK→約500ms後に`reset_usb_boot`。
  LOG_UART（UART0）側でも `bootsel` 行（大小不問・改行終端）で同一動作。
   Flash書き込みなし。PROTO_VER据置（Task 9のv4改訂時に統合）。
* EMULATE_MODE：`[0]=role（0=ProCon・1=Joy-Con (L)・2=Joy-Con (R)）`。範囲外（3以上）は
  拒否（0x18。CONFIG拒否式 `0x10|(TYPE&0x0F)` 通り）。Flash保存（TAG `BCEM`）・
  起動時復元。切替はWIRED_MODEと同型の再起動適用（受理後約500msで自発再起動。
  BTstack/CYW43/descriptorが起動時確定のため。変化なしの再送では再起動しない）。
  受理時は同じ輸送へ即時 STATUS ACK（FW 0.16 以降は CONTROLLER_INFO も付随）を返す。
  同じ種別の再指定にも応答する。周期 STATUS に依存せず、再起動前に受理を確認できる。
  STATE取込はrole非依存u32のまま。roleはCore0のpack/outputにのみ効く。
  追加コマンドのためPROTO_VERは4のまま（版交渉は不変。旧PCツールはそのまま動く）。
  FW_MINORは1→2に上げる（HELLO_ACK `[2]` が2を返す）。

### 5.7 RUMBLE (LEN=2、送出)

`[0]=左振幅0-255、[1]=右振幅0-255`。Switch HID-output 0x10
（packet counter 1B＋振動8B。BTstackはreport IDを外して渡すため
`report[0]`=counter、`report[1..8]`が振動本体）を復号した最新ampを
変化時のみ送出する。中立は (0,0)。outbox満杯で送出できなかった場合は
送出値を更新せず次tickに再試行する。

モータ毎ampはHF振幅とLF振幅の大きい方（`max`）：
HFは `(M[1] & 0xFE) >> 1` のindex線形 `(idx*255+50)/100`（中立`0x01`→0）、
LFは中立相対 `M[3]<=0x40→0`・それ以外 `((M[3]-0x40)*255+41)/82`
（`0x92`は実測最大LFバイトのためspan=82で正規化し255に届く）。
実測ベクタ（`log/COM3_2026_09_18.rumble_vib.txt` 全長一致集合）：

| raw8 | L | R | 出現数 |
|------|---|---|--------|
| `00 01 40 40 00 01 40 40`（対称中立） | 0 | 0 | 2077 |
| `00 01 40 40 00 00 00 00`（L中立） | 0 | 0 | 2411 |
| `00 00 00 00 00 01 40 40`（R中立） | 0 | 0 | 2412 |
| `00 45 40 52 00 00 00 00`（L-mid） | 87 | 0 | 2 |
| `00 00 00 00 00 45 40 52`（R-mid） | 0 | 87 | 2 |
| `00 45 40 52 00 45 40 52`（both-mid） | 87 | 87 | 7 |
| `80 00 60 92 80 00 60 92`（both-strong、LF駆動peak） | 255 | 255 | 3 |

### 5.8 PLAYER_INFO (LEN=2)

`[0]=lamp（SUB 0x30応答のplayer ID写し）、[1]=flags（bit0=IMU有効、bit1=振動有効、bit2=cap_saved、bit3-4=0x41 gyroレンジ選択子、bit5-6=0x41 accelレンジ選択子、bit7=0x41受信済み）`。
bit3-6はSwitchが要求したIMU感度レンジの可視化である（PC側は未知bitを無視してよい）。
bit7は `usb_imu_sensitivity_seen()` の写しで、0x41を実際に受信したかを示す。
bit0は無線probeのIMU有効と有線USBの0x40受信のORである。
bit2は `probe_cap_valid` の写し（取込済みwakeのFlash保存あり＝BEACON再生可）。
BEACON再生そのものは成功信号ではない（再生可否はbit2で判断する）。
初回SUB 0x30受信後に有効化し、変化時のみ送出する（lamp/flagsのバイト比較。
bit2以降の変化も送出対象）。STATUS_REQ受信時はSTATUSに付随して送出する。
PROTO_VER=4・LEN=2のまま（新規フレームなし・FW_MINOR据置）。

### 5.8.1 CONTROLLER_INFO (LEN=1)

`[0]=起動時に適用した role（0=ProCon、1=Joy-Con L、2=Joy-Con R）`。
FW 0.16 以降は、STATUS_REQ への応答・周期送信・CONFIG ACK など、STATUS の直後に同じ輸送へ送る。
Switch 未接続でも取得できる。EMULATE_MODE の保存後、再起動前は従来の適用値を返す。
新しい保存値は再起動後の応答で確認する。既存 STATUS 7B、PLAYER_INFO 2B とその意味は変更しない。
旧 FW は本フレームを送らないため、PC は未受信を ProCon と解釈してはならない。
未知 role も既知の種別へ丸めず不明として扱う。PC→Pico 方向では副作用なしで無視する。

### 5.9 COLOR_GET (LEN=0) / COLOR_INFO (LEN=12、送出)

`COLOR_GET`：LEN0。色読出要求。受理時は `COLOR_INFO` を送信箱に積む（戻り値は
`V3_IGNORE` のまま。`STATUS_REQ` 同形）。
`COLOR_INFO`：`[0..11]=RGB×4（本体・ボタン・左・右）`。RAM `spi_color_6050`
（13B）の先頭12Bの写し。13B目（不明1B・既定 `0x00`）は送出対象外。
RAM読出のみでFlash書込なし。`COLOR_INFO` はPico→PC送出型のため
PC→Pico方向ではdispatch対象外（無視・STATUS/PONG/RUMBLE/PLAYER_INFO同形）。
新規フレーム追加のためPROTO_VERは4のまま（版交渉は不変・EMULATE_MODE前例）。
FW_MINORは2→3に上げる（HELLO_ACK `[2]` が3を返す）。

### 5.10 RECONNECT (LEN=0)

`RECONNECT`：LEN0。Pico の**待機状態を明示的に解除**して能動再接続を再開させる。

背景（2026-10-01 実測）。Switch がコントローラを受け付けない状態（1台制限の
ゲームなど）では、Pico は `page → hid open → reason 0x13` を約10秒周期で
反復する。これは本体側の邪魔になる。修正で拒否3回 page を打ち切り
受動待機へ移行させたが、時間では自動では復帰しない。

- 復帰手段は2つ: (1) 本フレーム (2) Switch からの着信 page（既に budget を見ない経路）
- 時間減衰による自動再試行は**しない**。周期的に本体をノックしないことがこの修正の目的
- 動作: `FX_RECONNECT` として `exec_fx` が `link_rearm_reconnect()` を呼ぶ。
  拒否カウンタと page 予算を全量復帰させ、予算ぶんの再接続を試す
- 旧レートのまま `STATUS` を即時返送する（`BAUD_SET`/`BOOTSEL` と同形）。
  baud切替・`_tx_hold` 操作・再起動側の処理は行わない
- 応答が返ったことは「Picoが再接続を試みた」ことまでで、**Switchが受け入れた
  ことは含まない**。接続可否は UART0 ログの `hid open` で確認する
- 有線起動時は BT を上げないため無意味（`exec_fx` が `s_bt_init` でガード）

LEN≠0 は `ERR_BAD_LEN` で拒否し、待機状態は変化しない。
新規フレーム追加のため PROTO_VER は 4 のまま。FW_MINOR は 3→4 に上げる
（HELLO_ACK `[2]` が 4 を返す）。

### 5.11 ホスト側の義務: CONFIG系は1発では送らないこと

Pico は baud hunt 中（`baud_locked=0`）、**有効frame 2連続**で baud を確定し、
確定した瞬間に inbox を捨てる（`src/main.c:274-281`）。そのため:

- 1発送っても lock 消費に使われ、**命令は実行されない**
- 確定した1発も inbox purge で消えるので、実行にはさらに1発が要る
- hunt は `HUNT_DWELL_MS`(150ms) x 4スロット = **600ms 周期**

したがってホストは CONFIG系を **ACK が返るまで繰り返し送出**すること。
PokeCon 側は `BconTransport._send_until_status` が担う（80ms 間隔）。
これは host 側の怠りではなく、firmware の lock 方式が要求する手続きである。

**Idle 時の症状**: ホストが無通信だと Pico は永久に lock しない。BCON 行の
`baud=<idx>L` が `L` なら lock 済み、`H` なら hunt 中。`L` なら単発でも通る。

FW 側は「確定した frame も実行する」方向へ変えることもできる（purge をやめる）が、
purge には「未確定baudの産物を捨てる」という根拠があるため **PROTO_VER を上げる
変更**として扱う。現状は host 側で手続きを履行する方針。

### 5.12 ホスト側の補足: CDC路では単発で通る（§2.1）

CDC路にはbaud huntがないため、§5.11の繰返し手続きは不要（単発実行する。
繰り返してもよい）。`BAUD_SET` のACKはCDCへ返るがUART rateが切り替わる点に
注意（§2.1）。応答は要求元輸送にだけ返るため、UARTとCDCを同時接続した場合は
送った側の応答だけを見ること。
### 5.13 IMU_SAMPLE (LEN=12)

```
Off  Field  Size  説明
 0   AX      2    int16-LE 加速度X（Switch出力生値）
 2   AY      2    int16-LE 加速度Y（同上）
 4   AZ      2    int16-LE 加速度Z（同上）
 6   GX      2    int16-LE 角速度X（同上）
 8   GY      2    int16-LE 角速度Y（同上）
10   GZ      2    int16-LE 角速度Z（同上）
```

* PC→Pico方向のみ。200Hz（5ms）送信を想定。STATE（120Hz）と独立した周期で送る。
* 値はSwitch ProCon出力用の生値そのもの（量子化・軸変換はPC側で完了させる）。
  Picoは検証（LEN=12のみ受理）してサンプルを蓄積し、USB/BT 0x30を生成するたびに
  前回0x30以降に届いた全サンプルを1回だけ消費して3スロットへ詰める
  （report同期。最新3件リングではない）。
  - 3件: 到着順のまま3スロットへ入れる（5ms階段を保存。従来と同一）。
  - 3件未満: 到着順にgyroを置き、残りスロットのgyroは0。accelは最新サンプルを全スロットへ。
  - 4件以上: 最新2件をslot1/2に残し、それより古い全サンプルのgyro和をslot0へ畳む。
    3スロットのgyro合計は消費した全サンプルの合計に一致する。和はint64で計算し、
    int16飽和分は次スロットへ繰り越す。3スロットに収まらない分はラップさせず捨てる。
  - 新着0件の0x30: gyro=0・accel最新。前回消費したスロットを再生しない。
* 無線（BT）時はUSB-CDC輸送（§2.1）で同じ `T_IMU_SAMPLE` を受ける。BT 0x30への反映は
  §12.4、IMU 36B生成・role変換・`0x41`換算はUSB 0x30と同一実装（`usb_pack_imu36`）を共有する。
* 帯域：17B×200Hz=3.4KB/s（1Mbpsの3%未満）。STATEと合わせても余裕がある。
* timeout: 新着0件の0x30ではgyro=0（前回スロットを再生しない）。未消費サンプルは
  0x30が100ms来ない場合に破棄する（遅延レポートで古い動きを再生しない。100ms以内の
  バーストは積分を保存）。最終受信から500msで静止値（0,0,0x1000,0,0,0）へ落とす。
  100msを超えて遅延した未消費分は意図的に破棄し、その区間の角度は保存対象外。
* IMU未受信時の0x30 IMUは従来通り（ProCon=静止1g・Joy役=ゼロ）。
* 有効時の反映範囲：USB（有線）0x30 は role0（ProCon）のみ反映する。role1/2 は
  IMU未受信時と同じ静的値（36Bゼロ）を送る。BT（無線）は §12.4 の通り全roleで反映する。
* STATEのtimeout-neutral（§8・200ms）とは独立。IMU停止はボタンを解放しない。

### 5.14 KEYBOARD (LEN=8)

PC→Pico専用。HID keyboard（report protocol）の入力レポートを全状態で送る
（1フレーム欠落は次の変化フレーム／定期リフレッシュで完全復帰する）。

```
Off  Field  Size  説明
 0   MOD     1    修飾キー bit0=LCtrl / bit1=LShift / bit2=LAlt / bit3=LGUI /
                  bit4=RCtrl / bit5=RShift / bit6=RAlt / bit7=RGUI
 1   CONS    1    consumer予約（0固定。Picoは受信値を無視し、ホストへは常に0を送る）
 2   K0      1    HID Usage ID（0x00=なし）
 3   K1      1    同上
 4   K2      1    同上
 5   K3      1    同上
 6   K4      1    同上
 7   K5      1    同上
```

* 6KRO（同時6キー）。6キー超のRollOver表現・キーボードレイアウト変換・
  自動リピートはPC/Switch側の責務。Picoは値の変換をしない。
* 有効条件は有線USB profileのみ。無線（CDC）profileはフレームを受理して
  状態を保持するが、送出先のHID IFが無いため出力しない（エラーにしない）。
* 送出先は有線USBのHID instance 1（interface 1・report protocol・IN `0x82`・
  8B入力・`bInterval 8`）。report descriptorは8B入力に加えて1BのLED出力を
  持つが、OUT EPは持たずLEDは control SET_REPORT で受ける。
  Picoは受理した全状態遷移を16件のFIFOへ積み、EP readyごとに1件送る
  （同一1ms tickにpressとneutralが到着しても潰さない）。FIFO満杯時は
  最古を捨てる（診断 `kbdrop`）。mount直後は現在値を1回送る。
  ProConの`80 04`ハンドシェイクとは独立（キーボードは列挙後すぐ使える）。
* 安全停止：`T_NEUTRAL`・STATE timeout-neutral・unmountでは未送出FIFOを
  破棄し、現在値（通常は全ゼロ）を再送する。
* PCの義務：変化時即送。非中立（MODまたはキーが非0）の間は**100ms以内**で
  同じ全状態を再送する（UART/CDCのフレーム欠落でkey-upが失われるのを防ぐ）。
* 解放：`T_NEUTRAL`（全入力解放）とSTATE timeout-neutral（§8・200ms）は
  キーボード状態も0にする（撃ちっぱなし防止）。
* PokeCon ASCIIモード（`-DPOKECON_INPUT=1`）は対象外（v3バイナリ専用）。

## 6. CRC8

CRC-8/SMBUS（poly 0x07、init 0x00、 refin/refoutなし、xorout 0x00）。検査値 `crc8("123456789")=0xF4`。
対象 SYNC除外（TYPE..SEQ）。残存見逃し率 約1/256（破損フレームがsync/len通過条件下）。

## 7. 受信ステートマシン

蓄積バッファ上で反復：(1)先頭0xAB整列→(2)LEN検証（既知型は正確長）→(3)CRC検証。一致で確定・SEQ更新・コールバック、不一致でERR加算＋先頭1B前進（フレーム全体を捨てない）。満杯時は最古1B破棄＋ERR加算。部分フレーム停滞は次フレーム到来でCRC失敗→スライド復帰する（最大1フレーム損失）。

## 8. タイミング・安全

| 機構 | 規定 |
|------|------|
| STATE送信 | 変化時即送＋定期リフレッシュ（既定60Hz、上限1kHz） |
| USBポーリング | bInterval 8（実機写し）。低遅延は到着即report更新で確保 |
| timeout-neutral | 直近STATE（適用されたSTATE/NEUTRAL）から200ms無受信で全解放（キーボードも0）。PING・STATUS_REQ等の他frameでは延長しない |
| KEYBOARD送信 | PCは変化時＋非中立の間100ms以内で全状態を再送。Picoは変化時のみUSBへ送る（8B入力・HID keyboard/report protocol） |
| WDT | 2s。timeout-neutralとは別機構（前者=入力安全、後者=生存性） |
| USB監視 | unmount/suspendで即中立、再mountで復帰 |
| コア | dual-core可否はPoCで判定。不合格時はsingle-core＋1ms poll |

## 9. テストベクタ

正準生成器は `src/proto/protocol.c` の `frame_build`。CRC検査 `0xF4`。STATE例はu32全中立＋A押下（`BTN=0x00000002`）・SEQ任意で生成しテスト内で検証する（固定バイト列の手書きを避ける）。

## 10. PC側指針

HAT相当・Y反転・12bit pack・差分＋リフレッシュ・単一write()・方向別SEQ・HELLO・CONFIG送信・FTDI latency 1msはPC送信ラッパ1箇所に集約する。

## 11. 輸送写像表 (u32 → Switch 1 輸送3B)

線路u32 (VIIPER順・§5.1) は輸送非依存の論理値。Pico側pack関数
(`src/proto/pack.c` の `ctrl_pack_btn3`・`pack_stick_12bit`) で吸収する。
BT 3BとUSB 0x30ボタン3Bは任天堂が同一順序のため、両表は同値である
(実装は単一のpack関数を共有する)。

| u32 bit | ボタン | BT byte.bit | USB byte.bit | 備考 |
|---------|--------|-------------|--------------|------|
| 0 | B | B0.b2 | B0.b2 | |
| 1 | A | B0.b3 | B0.b3 | |
| 2 | Y | B0.b0 | B0.b0 | |
| 3 | X | B0.b1 | B0.b1 | |
| 4 | R | B0.b6 | B0.b6 | |
| 5 | ZR | B0.b7 | B0.b7 | |
| 6 | Plus(+) | B1.b1 | B1.b1 | |
| 7 | R押込 | B1.b2 | B1.b2 | |
| 8 | Down | B2.b0 | B2.b0 | 斜めは2bit同時 |
| 9 | Right | B2.b2 | B2.b2 | 斜めは2bit同時 |
| 10 | Left | B2.b3 | B2.b3 | 斜めは2bit同時 |
| 11 | Up | B2.b1 | B2.b1 | 斜めは2bit同時 |
| 12 | L | B2.b6 | B2.b6 | |
| 13 | ZL | B2.b7 | B2.b7 | |
| 14 | Minus(-) | B1.b0 | B1.b0 | |
| 15 | L押込 | B1.b3 | B1.b3 | |
| 16 | Home | B1.b4 | B1.b4 | |
| 17 | Capture | B1.b5 | B1.b5 | |
| 18 | GR | — (落とす) | — (落とす) | Switch 1輸送に位置なし |
| 19 | GL | — (落とす) | — (落とす) | 同上 |
| 20 | C | — (落とす) | — (落とす) | 同上 |
| 21 | Headset | — (落とす) | — (落とす) | 同上 |
| 22-31 | 予約 | — (落とす) | — (落とす) | 0送信・受信側は無視 |

B0.b4/b5 (右SR/SL)・B1.b6・B2.b4/b5 (左SR/SL) に相当するu32 bitは存在しない。
pack出力は常に0 (ProConにSR/SLはない)。

Joy-Con role写像 (EMULATE_MODE=1/2。`src/bt/personality.c` の `joy_pack_btn3` 通り)。
線路u32に新しいbitは追加しない。Joy側に物理位置のないボタンは落とす。
消費した肩ペアはSL/SRに転用する（L側: R→SL・ZR→SR、R側: L→SL・ZL→SR）。
輸送bit配置は両Joy共通で B0=`Y/X/B/A/SR/SL/R/ZR`、
B1=`Minus/Plus/R押込/L押込/Home/Capture`、B2=`Down/Up/Right/Left/SR/SL/L/ZL`。

Joy-Con (L) allowlist：

| u32 bit | ボタン | Joy byte.bit | 備考 |
|---------|--------|--------------|------|
| 14 | Minus(-) | B1.b0 | |
| 15 | L押込 | B1.b3 | |
| 17 | Capture | B1.b5 | |
| 8 | Down | B2.b0 | |
| 11 | Up | B2.b1 | |
| 9 | Right | B2.b2 | |
| 10 | Left | B2.b3 | |
| 5 | ZR→左SR | B2.b4 | ProCon B0.b7位置では出さない（消費） |
| 4 | R→左SL | B2.b5 | ProCon B0.b6位置では出さない（消費） |
| 12 | L | B2.b6 | |
| 13 | ZL | B2.b7 | |

B0は全0。落とす：A/B/X/Y・Plus・Home・R押込（左半分に位置なし）。

Joy-Con (R) allowlist：

| u32 bit | ボタン | Joy byte.bit | 備考 |
|---------|--------|--------------|------|
| 2 | Y | B0.b0 | |
| 3 | X | B0.b1 | |
| 0 | B | B0.b2 | |
| 1 | A | B0.b3 | |
| 13 | ZL→右SR | B0.b4 | ProCon B2.b7位置では出さない（消費） |
| 12 | L→右SL | B0.b5 | ProCon B2.b6位置では出さない（消費） |
| 4 | R | B0.b6 | |
| 5 | ZR | B0.b7 | |
| 6 | Plus(+) | B1.b1 | |
| 7 | R押込 | B1.b2 | |
| 16 | Home | B1.b4 | |

B2は全0。落とす：十字キー・Minus・Capture・L押込（右半分に位置なし）。

片手Joyに無い側のスティックは中央埋めする（live側のみ実値）。
欠側は `0x800` をpackする（`pack_stick_12bit(0x800,0x800)` の出力が中央値）。
Joy-Con (L) は右スティックを、Joy-Con (R) は左スティックを中央埋めする。
ProConは両スティックlive（従来通り）。

輸送report層の固定加工 (pack関数の外・各輸送のbuilderが行う):

- USB 0x30/0x21: `btn[1] |= 0x80`、`btn[2] &= 0xCF`、電池 `0x91`、振動 `0x09`
  (2wiCC ControllerData互換。wakecon `usb_pack_controller_data` 通り)。
- BT 0x30: 生3Bのまま。電池 `0x80`、振動 `0x08` (wakecon `hid.c` 通り)。

スティック12bit化 (両輸送共通):

- `x12 = x8 << 4`、`y12 = 4096 − (y8 << 4)` (4095でclamp)。
- Y反転はPC側で済ませる (§5.1)。Picoは8bit値をそのままpackする。

## 12. USB写し固定値 (Task 3)

- Device: USB 2.00・EP0 64B・`057E:2009`・`bcdDevice 0x0200`
  (ToadKing写し。`0x0210` 説あり。ドック検証で確認し確定する)。
- Config一式66B: 純正ProCon部分（Remote Wakeup・500mA・IF0・IN `0x81`/OUT `0x01`
  各64B・`bInterval 8`）は41B分バイト不変。末尾にkeyboard IF 25B
  （IF1・HID keyboard/report protocol・IN `0x82`・8B・`bInterval 8`）を追加する。
- HID report 203B (ToadKing写し。入力 `0x30`・`0x21`/`0x81`、
  出力 `0x01`/`0x10`/`0x80`/`0x82`) ＋ keyboard report **69B**
  （HID-Project BootKeyboard互換。レポートIDなし。8B入力=
  modifiers＋consumer予約＋key×6、1B出力=LED。key usage 0x00-0xE7）。
  出典: NicoHood/HID `SingleReport/BootKeyboard.cpp`。Arduino標準Keyboard
  （レポートID 2・LED出力なし）はSwitchが無反応だったが、この記述子は
  Switchで入力できた実績がある（2021-01 Reddit/r/arduino）。
- Keyboard IF: `bInterfaceClass=HID`・subclass=0・protocol=0
  （**report protocol**。ホストは69B descriptorを解析する）。
  HIDインスタンス1が担当し、`T_KEYBOARD`（§5.14）の8Bをそのまま送る。
  `GET_REPORT`(input) は現在の8Bを返す。LEDの control `SET_REPORT` は
  受けてACKし、状態は使わない（OUT EPは持たない）。
  有線profile専用（無線CDC profileはHID IFを列挙しない）。
- 文字列: `Nintendo Co., Ltd` / `Pro Controller` / `000000000001` (純正固定値)。
- SPI `0x6000` 域 (シリアル) は `0xFF` で答える (実機風値を返すと
  Switch 2が `2162-0002` で落ちる実測のため。2wiCCも同運用)。
  ※「シリアル0xFF」とはこのSPI域の事。USB文字列シリアルは上記固定値のまま。
- SPI色 `0x6050` (13B。既定グレー系。`COLOR_SET` で書換・Task 4)。
  内訳: 本体RGB・ボタンRGB・左グリップRGB・右グリップRGB (左右独立)・不明1B。
  左右同色でも別々に保持する。`0x601B=0x01` (色情報あり) が無いとSwitchは
  デフォルト色を使い `0x6050` を無視する (dekuNukem準拠)。
  注意: Switch側は初回接続時の色をキャッシュするため、色定義を変えた場合は
- ハンドシェイク: `80 04` 受信で入力開始、`80 05`・unmountで中立＋再待機。
- 0x30送信周期: 15ms（gyro-mini実機で受理確認。純正相当: 3試料x5ms。
  旧8msはbInterval写しだったがIMU受理には15msが必要）。
- timer刻み: 5ms（`ms/5`。15ms周期でレポート毎+3。純正相当 espp: 4.96ms。
  旧 `ms>>5` 32ms刻みはSwitchがIMUを無視する）。
- 静止IMU: 加速度Z=0x1000（4096=1g。純正実測≒4104。旧0x4000=4gは異常値扱い）。
 - 無線OFF要求: CYW43/BT動作中はSwitch 2ドックがUSB列挙しない実測
   (wakecon知見) のため、有線FWは無線を上げない。最終FWは `WIRED_MODE`
   (Task 4) で無線停波を管理する。

## 12.1 USB role別値 (EMULATE_MODE)

roleは起動時に1回だけ確定する（USB列挙より先。範囲外はProCon扱い）。
PID以外は全role同一（VID・bcd・EP・間隔・構成（66B・keyboard IF込み）は不変）。

| role | PID | 製品名 | 備考 |
|------|-----|--------|------|
| 0=ProCon | 0x2009 | `Pro Controller` | 従来値と同一 |
| 1=Joy-Con (L) | 0x2009 | `Pro Controller` | Plan A（PABotBase2の応答を参考にUSB記述子は2009単一。Joyは応答内容で表現、有線HW検証済み） |
| 2=Joy-Con (R) | 0x2009 | `Pro Controller` | Plan A（同上、有線HW検証済み） |

製造者・シリアルは全role同一（`Nintendo Co., Ltd` / `000000000001` 純正固定値のまま）。
`0x02` 機器情報応答の種別のみrole依存（ProCon=0x03・L=0x01・R=0x02）。
fwはProCon=`03 48`（2wiCC実働値。BTの `03 8B` ではない）、Joy=`04 33`（PABotBase2の応答を参考にした値）。
`81 01` の種別は全role `0x03`（PABotBase2の応答を参考にした値）。
電池は全role `0x91`、Joy の `0x30` IMU は未受信時36Bゼロ（PABotBase2の応答を参考にした値。有効時は§5.13を反映）。有線では role0 以外 IMU サンプルを載せない（§5.13）。
role=0は従来バイトと同一。
診断用に `JOY_USB_PID_2007=1` でビルドすると role2 の PID だけ 0x2007 になる
（WebHID 等の外部実装に Joy-Con R として認識させる検証用。既定 0 は上表どおり
全 role 0x2009）。

Joy-R の `0x30` IMU は **Rx(180°) = Y,Z反転**（加速度・ジャイロとも同順）で
ProConフレームから変換する（`src/usb/usb_hid.c` `k_joy_negate_axis`）。
根拠: 実機 Joy-Con R の生値は平坦時 **Z=−1g**（ProConは+1g）で、カーネル
(`hid-nintendo.c joycon_parse_imu_report`) も右Joy-ConのY,Zを反転して
ProConフレームへ揃える。ProCon生値からJoy-Con Rの生値を合成するには同じ反転を掛ける。
2026-10-22 実機: 反転なし（net恒等）では重力が+Zのままコンソールへ渡り、
平坦時に視点が上を向いて視点リセットも効かなくなった（反転ありで解消）。
**前提**: PC側 `[IMU]` の軸変換（`accel_axes`/`gyro_axes`/`*_signs`）は恒等に
しておくこと。PC側で90°回転を重ねると role0 まで回り、この反転の意味が壊れる。
PC側は `[IMU] accel_*/gyro_axes・signs` で同じ変換を重ねられる
（HID直結でも適用）。
較正（`0x10` の `0x6020`/`0x6080`/`0x603D`）は **実ProConの実測値**を返す。
PCの生値が実ProCon由来のため。role2 では原点ベクトルと水平オフセットを
**Rx(180°)（Y,Z反転）** で回す（`JOY_SPI_CAL_ROT`。`0`=なし/`1`=YZ/`4`=XZ、既定`1`）。
これは 0x30 本体の軸写像とは独立で、実機で動作確認済みの校正値側の回転を
A/B するためのもの。
実測値は `tools/procon_spi.py` で取得（0x10は4byteアドレス+1byteサイズ）。
`0x41`（IMU感度）は ACK 形を変えず先頭2引数（gyro, accel）を保持し、
role=2 の `0x30` 出力を要求レンジへ換算する（PC側生値は ±2000dps/±8G 前提。
既定値 3/0 では恒等）。role=0/1 は換算しない（従来バイト不変）。

## 12.2 BT role別値 (EMULATE_MODE)

roleは起動時に1回だけ解決する（範囲外はProCon行にfallback）。
GAP名・CoD・機器情報は `PERSONALITY_TABLE`（`src/bt/personality.c`）の行を使う。

| role | GAP名 | CoD | 機器情報種別 | fw |
|------|-------|-----|--------------|-----|
| 0=ProCon | `Pro Controller` | 0x2508 | 0x03 | `03 8B`（従来バイトと同一。出典：`src/bt/hid.c` 機器情報・`src/bt/switch_hid.h`） |
| 1=Joy-Con (L) | `Joy-Con (L)` | 0x2508 | 0x01 | `03 48`（出典：switchnotes console_pairing_session 機器情報・hid-nintendo.c JoyL種別。USB文字列と異なりBT値は実測由来） |
| 2=Joy-Con (R) | `Joy-Con (R)` | 0x2508 | 0x02 | `03 48`（出典：同上 console_pairing_session 機器情報・hid-nintendo.c JoyR種別） |

MACはrole-tagged：素MACを写し最終バイトに `(role & 0x03)` をXORする
（`personality_mac`。`src/bt/personality.h` 通り）。
role0は恒等（XOR 0）のためProCon配線バイト不変。
SwitchはMAC単位でペアを覚えるためrole別MACが必須。
SDPのHID名は `SWITCH_HID_NAME` を維持する（row側のGAP名はGAP専用）。
Report descriptorバイトは全role共通・無変更（Joyも同形のため）。

## 12.3 SPI Joy応答（USBとBTで異なる）

Joy role（EMULATE_MODE=1/2）の SPI 応答は輸送で異なる。ProCon role の応答は
従来どおり（BT は `spi_find` の表値、USB は §12.1 の実測上書き）である。

USB（`build_spi_response_joy`、`src/usb/usb_hid.c`）:

- `0x6000`: 常に `0xFF`（serial-none。ProCon と同じ理由）。
- `0x6050`: `spi_color_6050` の先頭 `min(want,13)`B（`COLOR_SET` 値を反映）。
- `0x601B`: `0x01`（色情報あり）。
- `0x6020`: 実 ProCon の実測較正 `SPI_6020_PROCON_MEASURED`。role2 は
  Rx(180°)=Y,Z 反転（`JOY_SPI_CAL_ROT=1`、既定）で回す。
- `0x603D`: 実 ProCon の実測較正 `SPI_603D_PROCON_MEASURED`。
- `0x6080` 帯: 先頭6B（水平オフセット）を Joy-Con 基準値 `SPI_6080_JOY_BASE`
  で置換し、role2 は Rx(180°) で回す。残りは共有表値。
- `0x6086`: `0xFF`。
- 既知表（`spi_find`）の他の番地: 表値。
- `0x8010`-`0x803F`: `0xFF`（未較正個体の値）。
- `0x6000`-`0x8FFF` の残り: `spi_joy_blank` のゼロ埋め。
- 範囲外: `0xFF` 埋め＋ACK（USB はホストを止めない）。

BT（`reply_spi`、`src/bt/hid.c`）:

- `0x6050` / `0x601B`: 色例外。共有 `spi_color_6050` / `0x01` を返す。
- `0x6000`-`0x8FFF` の他: `spi_joy_blank` のゼロ埋め＋ACK `0x90`。
- 範囲外: 無応答。
- ProCon role は `spi_find` の表引きのまま。USB の実測上書きは BT に及ばない。

実 Joy-Con の SPI 実値は未採取のため、USB は「実 ProCon 実測値を role 変換で
回したもの」、BT はゼロ埋めを暫定値として使う。診断ビルドでは
`src/usb/joy_spi_override.h` の `JOY_SPI_HAVE_OVERRIDE=1` で実 Joy-Con R の
採取値を優先できる（既定0）。

## 12.4 BT 0x30 の IMU（無線ジャイロ）

`0x40`（IMU有効）を受けた接続では BT 0x30 を **50B** で返す。
`A1`（HIDPヘッダ）+ 48B本体 = 12B状態（`A1 30 timer 80 btn3 stick6 08`）+ 36B IMU
（3試料x12B = accXYZ LE16 + gyroXYZ LE16）。HID記述子の 0x30 本体48Bと一致する。
`0x40` の値が0・未受信の間は従来通り **14B**（`A1 30 timer 80 btn3 stick6 08`）。

- IMU 36B の生成は USB 0x30 と同一実装（`usb_pack_imu36`。`src/usb/usb_hid.c`）。
  role変換（role2 の Rx(180°)=Y/Z反転。§12.1）・`0x41` 感度換算・未受信時の静止値
  （ProCon=静止1g・Joy役=36Bゼロ）はUSBとバイト一致する。BT側に複製を持たない
  （`src/bt/hid_pack.c` は A1/30/12Bの組み立てとIMU 36Bの貼付のみ）。
  サンプル消費もUSB 0x30と同じくreport同期で、0x30を組む時に前回以降の未消費分を
  1回だけ `bcon_imu_take3()` で取り出す。0x21応答はIMUを持たないため消費しない。
- 送信周期：full mode の定期送信は 15ms 統一（BTstack タイマ実測 ~16.5ms）。PC から `T_IMU_SAMPLE` を実受信中のみ 15ms 固定、非ストリーミング時は入力変化で即送信（実入力同士は `time_us_32()` による最小 3ms ガード＋`s_input_dirty` リトライ）。ペア前（full mode 前）は 100ms の空 `A1 00` のまま。
- `timer`（0x30 `[2]`・0x21 `[2]`）は共有単調 5ms タイマ（`src/proto/switch_timer.h` の `switch_timer_t`。通常間隔は厳密 5.000ms/tick、5ms 未満の連続送出は同値重複・逆行防止のため +1）。15ms 周期ではレポート毎に +3 進む。
- `0x41`（IMU感度）はUSBと保持値を共有する（`usb_imu_set_sensitivity`）。ACK形は従来と同じ
  `0x80 0x41` で、role2 の 0x30 換算に効く（既定 3/0 は恒等）。
- timeout は §5.13 のまま：100ms で gyro→0（3スロットにも適用）、500ms で静止値。
- IMU有効時も `0x21` 応答は従来の 50B（0埋め）で変わらない。36Bを削って短くしない
  （IMUが成立しない）。
