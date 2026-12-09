# 使い方

[English](#english)

## ROM と設定

`ace68k.exe` と同じ場所の `system` に、X68000 XVI の IPL ROM と文字 ROM を置きます。環境を切り替えるには `--system-dir DIR` で別のフォルダーを指定します。

| ファイル | サイズ | 用途 |
| --- | --- | --- |
| `IPLROMXV.DAT` | 128 KiB | XVI IPL、必須 |
| `CGROM.DAT` | 768 KiB | 文字 ROM、必須 |
| `SCSIINROM.DAT` | 8 KiB | 内蔵 SCSI を使う場合 |
| `SCSIEXROM.DAT` | 8 KiB | 拡張 SCSI を使う場合 |

設定は `settings.json`、通常環境の SRAM は `sram.bin` に保存されます。HDD イメージも `system` に置き、相対パスで登録すれば、エミュレーターの終了後にフォルダーごとバックアップ・移行できます。初回の既定値は 2 MiB、16 MHz、フロッピー 2 台です。

## ディスクの起動と保存

- **メディア → ドライブ 0 → 装填** でフロッピーを装填し、**マシン → ドライブ 0 からコールドブート** を選びます。2HD XDF／HDM は書き込み可能で装填できます。XDF／HDM、2HD D88、タイプ 0 DIM は読み取り専用で使えます。連結 D88 は先頭イメージを使用します。
- 書き込み可能なフロッピーの変更はメモリ上に保持します。**別名で保存** で新しいイメージへ保存できます。変更が残ったまま排出・交換・コールドブート・終了すると、保存・破棄・キャンセルを選べます。
- **マシン → 設定 → ハードディスク** で通常環境に HDD を登録します。SASI は装置 0 に1台、SCSI は内蔵・拡張のいずれか一方に ID 0〜6 で最大7台を接続できます。接続はコールドブートで反映し、起動先はゲストの SRAM 設定に従います。
- 通常環境の起動時に登録済み HDD イメージが見つからない場合は、対象パスを通知し、該当する接続を設定から取り除いて起動を続けます。
- **メディア → 一時ハードディスク起動** を使うと、専用の初期 SRAM で起動します。**End** で一時環境をリセットし、**電源投入／コールドブート** で通常環境に戻ります。HDD を書き込み可能で開くと、通常接続でも一時起動でも変更がイメージに即時反映されます。
- **メディア** から、Human68k 用に初期化済みの 2HD XDF／HDM、SASI HDF（10／20／40 MiB）、SCSI HDS（1 MiB 刻み、最大 2 TiB）を作れます。新しい HDD は Human68k の `FORMAT` などで初期化してください。作成できる容量は保存先の空き容量とファイルサイズ上限にも依存します。

ウィンドウと全画面の下端に、フロッピーはドライブごと、SASI／SCSI HDD は共通の1灯でアクセスランプを表示します。読み書きやシークなどの動作中に点灯し、アクセス後も約150 ms 点灯します。既定は表示です。**表示 → ディスクアクセス** で切り替えた設定は次回起動時にも復元されます。非表示にするとウィンドウはランプ分だけ縮みます。

## 操作と起動オプション

| 操作 | キーまたはメニュー |
| --- | --- |
| リセット | **End** |
| 全力駆動の切り替え | **F12** |
| マウス捕捉の切り替え | **F11** |
| XF1〜XF5 | **F13〜F17**、または **マシン → XF キーを送る** |
| 全画面への切り替え | **表示** メニュー。全画面中は右クリックでメニューを開く |
| ゲームパッドの接続先 | **マシン → ジョイスティック** のポート 1／2。十字キーまたは左スティックで移動し、下側と右側のフェイスボタンがトリガー A／B |
| MIDI 出力 | **マシン → MIDI 出力** で Windows の出力先を選ぶ。全力駆動中は MIDI 送信を停止 |

描画フィルター（既定は Pixel Art）、XVI の音声フィルター、デバイスウェイトは **マシン → 設定** で切り替えられます。音声フィルターとデバイスウェイトの既定は有効です。

デバイスウェイトは GVRAM／TVRAM のバス待ち、MFP の読み出し待ち、フロッピーのシーク・回転待ちに適用されます。

**表示 → ストレッチ** では、960×720 の映像領域に対して 1.0／0.5／1.5／2.0／3.0／4.0 倍の固定サイズを選べます。既定は 1.0 倍で、倍率は設定ファイルに保存します。全画面からウィンドウに戻ると選んだ倍率が適用されます。

終了時の表示モードと最後のウィンドウ位置は、次回起動時に復元されます。保存した位置が画面外になる場合は、利用できる画面で操作できる位置へ調整します。全画面のアクセスランプ帯の左右端は、ゲスト映像の左右端にそろいます。

| オプション | 指定値 |
| --- | --- |
| `--ram MIB` | 1〜12 |
| `--clock MHZ` | 10 または 16 |
| `--drives N` | 2〜4 |
| `--system-dir DIR` | 環境フォルダー |
| `--audio-filtering MODE` | `on` または `off` |
| `--scaling-filter MODE` | `pixelart`、`nearest`、`bilinear` |
| `--lang MODE` | `auto`（OS の優先言語）、`ja`、`en` |
| `--help` | 標準出力にヘルプを表示して終了 |

起動オプションは保存済み設定より優先し、その実行に適用されます。X68030、セーブステート、MIDI 入力、複数の HDD バスの同時接続は対象外です。

## English

### ROMs and settings

Place the X68000 XVI IPL and character ROMs in the `system` directory next to `ace68k.exe`. Use `--system-dir DIR` to select another system directory.

| File | Size | Purpose |
| --- | --- | --- |
| `IPLROMXV.DAT` | 128 KiB | XVI IPL, required |
| `CGROM.DAT` | 768 KiB | Character ROM, required |
| `SCSIINROM.DAT` | 8 KiB | For internal SCSI |
| `SCSIEXROM.DAT` | 8 KiB | For expansion SCSI |

Settings are stored in `settings.json`, and SRAM for the regular environment is stored in `sram.bin`. Place HDD images inside `system` and register them with relative paths to back up or move the environment by copying the entire directory after exiting the emulator. The initial defaults are 2 MiB, 16 MHz, and two floppy drives.

### Booting and saving disks

- Insert a floppy under **Media → Drive 0 → Insert** and choose **Machine → Cold boot from Drive 0**. You can mount 2HD XDF and HDM images as writable. XDF and HDM, 2HD D88, and type 0 DIM can be mounted read-only. For a multi-image D88, ace68k uses the first image.
- Changes to writable floppies are held in memory. Use **Save as** to write them to a new image. If changes are pending when you eject, replace, cold boot, or quit, you can save, discard, or cancel.
- Register drives for the regular environment under **Machine → Settings → Hard disks**. SASI supports one drive at unit 0. SCSI supports up to seven drives at IDs 0–6 on either the internal or expansion bus. Connections take effect on cold boot, and the guest's SRAM settings select the boot device.
- If a registered HDD image is missing when the regular environment boots, ace68k reports the path, removes the connection from settings, and continues booting.
- **Media → Temporary hard disk boot** starts with separate, freshly initialized SRAM. Press **End** to reset within the temporary environment or choose **Power on / cold boot** to return to the regular environment. Changes to a writable HDD are applied immediately to its image in either mode.
- The **Media** menu can create a 2HD XDF or HDM formatted for Human68k, a SASI HDF (10, 20, or 40 MiB), or a SCSI HDS (in 1 MiB increments up to 2 TiB). Initialize new HDDs in the guest with a utility such as Human68k `FORMAT`. The available space and file size limit of the destination also limit image creation.

The bottom strip shows one indicator per floppy drive and a shared HDD indicator for SASI and SCSI in both windowed and fullscreen modes. The indicators light during operations such as reads, writes, and seeks, and stay lit for about 150 ms afterward. **View → Disk activity** controls visibility and saves the choice for the next launch. Hiding the indicators shrinks the window by the height of the strip.

### Controls and startup options

| Action | Key or menu |
| --- | --- |
| Reset | **End** |
| Toggle full speed | **F12** |
| Toggle mouse capture | **F11** |
| XF1–XF5 | **F13–F17**, or **Machine → Send XF key** |
| Enter fullscreen | **View → Full screen**. Right-click to open the menu in fullscreen |
| Assign a gamepad | **Machine → Joystick**, port 1 or 2. The D-pad or left stick moves, and the bottom and right face buttons act as triggers A and B |
| MIDI output | Choose a Windows output device under **Machine → MIDI Output**. MIDI transmission pauses at full speed |

The **Machine → Settings** menu controls the scaling filter (Pixel Art by default), the XVI audio filters, and device waits. Audio filtering and device waits are enabled by default.

Device waits apply to GVRAM and TVRAM bus accesses, MFP reads, and floppy seek and rotational delays.

**View → Stretch** selects a fixed window size of 1.0×, 0.5×, 1.5×, 2.0×, 3.0×, or 4.0× the base 960×720 video area. The default is 1.0×. The selected factor is saved and takes effect again when returning from fullscreen.

On the next launch, ace68k restores the display mode used at exit and the last windowed position. If the saved position is off-screen, ace68k moves the window onto an available display so its controls remain accessible. In fullscreen, the disk activity strip aligns with the left and right edges of the guest image.

| Option | Values |
| --- | --- |
| `--ram MIB` | 1–12 |
| `--clock MHZ` | 10 or 16 |
| `--drives N` | 2–4 |
| `--system-dir DIR` | System directory |
| `--audio-filtering MODE` | `on` or `off` |
| `--scaling-filter MODE` | `pixelart`, `nearest`, or `bilinear` |
| `--lang MODE` | `auto` (OS language preference), `ja`, or `en` |
| `--help` | Print help to standard output and exit |

Startup options override saved settings for the current session. X68030, save states, MIDI input, and simultaneous use of multiple HDD buses are outside the supported scope.
