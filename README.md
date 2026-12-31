# ace68k

[English](#english)

ace68k は Windows 11 x64 向けの SHARP X68000 エミュレーターです。独自の MC68000 コアを備え、X68000 XVI 相当の機能を中心に実装しています。

- CPU は 10／16 MHz、RAM は 1〜12 MiB。フロッピードライブは 2〜4 台
- 2HD フロッピー、SASI／SCSI HDD の起動と読み書き。ブランクイメージの作成にも対応
- [Windows フォルダー共有](docs/USAGE.md#windows-フォルダー共有)。WINDRV.SYS または WindrvXM.SYS を使って Human68k から読み書き可能
- YM2151 FM、MSM6258 ADPCM、CZ-6BM1 相当の MIDI OUT
- 日本語・英語の UI、ウィンドウ・全画面表示、キーボード・マウス・2 ボタンのジョイパッド

## はじめに

1. [ビルド手順](docs/BUILD.md)に従って `ace68k.exe` を用意します。
2. 実行ファイルの隣に `system` フォルダーを作り、手元の XVI IPL `IPLROMXV.DAT` と文字 ROM `CGROM.DAT` を置きます。ROM、Human68k、ゲームのイメージは別途用意してください。
3. `ace68k.exe` を起動します。フロッピーから起動するには **メディア → ドライブ 0** でイメージを装填し、**マシン → ドライブ 0 からコールドブート** を選びます。

- [使い方・ROM 配置・キー操作](docs/USAGE.md)
- [ビルドとテスト](docs/BUILD.md)
- [MIT ライセンス](LICENSE)と[第三者ソフトウェア](THIRD_PARTY_NOTICES.md)

## English

ace68k is a SHARP X68000 emulator for Windows 11 x64. It uses an original MC68000 core and focuses on features of the X68000 XVI.

- 10 and 16 MHz CPU modes, 1–12 MiB of RAM, and two to four floppy drives
- Boot and read/write support for 2HD floppies and SASI/SCSI hard disks, with blank image creation
- [Windows folder sharing](docs/USAGE.md#windows-folder-sharing) with read/write access from Human68k using WINDRV.SYS or WindrvXM.SYS
- YM2151 FM, MSM6258 ADPCM, and CZ-6BM1-compatible MIDI OUT
- Japanese and English UI, windowed and fullscreen display, keyboard, mouse, and two-button gamepads

### Getting started

1. Follow the [build instructions](docs/BUILD.md#english) to build `ace68k.exe`.
2. Create a `system` folder next to the executable and add your own XVI IPL `IPLROMXV.DAT` and character ROM `CGROM.DAT`. Supply your own ROMs, Human68k, and game images.
3. Launch `ace68k.exe`. To boot from a floppy, insert an image under **Media → Drive 0** and choose **Machine → Cold boot from Drive 0**.

- [Usage, ROM layout, and keyboard controls](docs/USAGE.md#english)
- [Build and test](docs/BUILD.md#english)
- [MIT License](LICENSE) and [third-party software](THIRD_PARTY_NOTICES.md#english)
