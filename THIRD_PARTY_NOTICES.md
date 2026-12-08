# 第三者ソフトウェア

[English](#english)

- **D88 イメージ処理と Sinc リサンプラー** は ace88 をもとにしており、ace68k の一部としてルートの MIT ライセンスで配布しています。 [流用元の ace88](https://github.com/ACoward-Kakuyomu/ace88) · [LICENSE](LICENSE)
- **ymfm** の YM2151 実装を同梱しています。 [取り込み元 `81aec25`](https://github.com/aaronsgiles/ymfm/tree/81aec25ccbb98f4873a255f7551ac4dadac59b4a) · [BSD 3-Clause ライセンス](third_party/ymfm/LICENSE)
- **nlohmann/json** v3.12.0 の単一ヘッダーを設定ファイルの読み書きに使用しています。 [上流 v3.12.0](https://github.com/nlohmann/json/tree/v3.12.0) · [MIT ライセンス](third_party/nlohmann/LICENSE.MIT)
- **SDL3 3.4.20** は Windows 版で外部 SDK の DLL を使用します。ビルド時に SDK の zlib ライセンスを `SDL3-LICENSE.txt` として出力先にコピーします。 [公式 VC 開発パッケージ](https://github.com/libsdl-org/SDL/releases/tag/release-3.4.20)

## English

- The **D88 disk image code and Sinc resampler** come from ace88 and are distributed as part of ace68k under the MIT License at the repository root. [ace88 source project](https://github.com/ACoward-Kakuyomu/ace88) · [LICENSE](LICENSE)
- **ymfm** provides the bundled YM2151 implementation. [Upstream commit `81aec25`](https://github.com/aaronsgiles/ymfm/tree/81aec25ccbb98f4873a255f7551ac4dadac59b4a) · [BSD 3-Clause License](third_party/ymfm/LICENSE)
- **nlohmann/json** v3.12.0 is bundled as a single header for reading and writing settings. [Upstream v3.12.0](https://github.com/nlohmann/json/tree/v3.12.0) · [MIT License](third_party/nlohmann/LICENSE.MIT)
- **SDL3 3.4.20** is supplied by an external SDK for the Windows application. The build copies the SDK's zlib license to the output directory as `SDL3-LICENSE.txt`. [Official VC development package](https://github.com/libsdl-org/SDL/releases/tag/release-3.4.20)
