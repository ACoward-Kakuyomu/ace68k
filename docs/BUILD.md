# ビルドとテスト

[English](#english)

## Windows x64 でビルド

Visual Studio 2026 の「C++ によるデスクトップ開発」、Windows SDK、CMake 4.2 以上を用意します。公式の SDL3 3.4.20 VC 開発パッケージ `SDL3-devel-3.4.20-VC.zip` を展開し、同梱の `cmake` ディレクトリを指定します。公開リポジトリのルートから PowerShell で実行してください。 [SDL3 3.4.20](https://github.com/libsdl-org/SDL/releases/tag/release-3.4.20)

```powershell
$sdl = 'C:\SDK\SDL3-3.4.20\cmake'
cmake --preset windows-x64-sdl "-DSDL3_DIR=$sdl"
cmake --build --preset windows-x64-sdl -- /nr:false
ctest --preset windows-x64-sdl
& .\build\windows-x64-sdl\Release\ace68k.exe --help | Out-String
```

実行ファイル、SDL3 DLL、SDL3 と nlohmann/json のライセンス文書は `build/windows-x64-sdl/Release` に生成されます。起動に必要な ROM は [使い方](USAGE.md)を参照してください。実行先に Visual C++ ランタイムがなければ、[Microsoft Visual C++ 再頒布可能パッケージ（x64）](https://learn.microsoft.com/ja-jp/cpp/windows/latest-supported-vc-redist/) を導入してください。

ビルドと同梱の CTest は ROM やディスクイメージを使わずに実行できます。コアとヘッドレスのトレースツールだけをビルドするには、構成・ビルド・テストの各コマンドで `windows-x64` プリセットを使います。この構成では `SDL3_DIR` の指定は不要です。

`ace68k_trace.exe` の `--until-ms MSEC` は、ゲストの起動から指定した仮想時刻に達したところで実行を止めます。`--frame` と組み合わせると、その時点で完成している直近の映像フレームを保存できます。命令数の上限は引き続き適用され、指定時刻より先に上限に達するとエラーになります。

Windows の共有機能だけをテストするには `ctest --preset windows-x64-sdl -R windrv` を実行します。ポートの応答と、ビルド先の `local` 内に作る一時フォルダーでのファイル操作を確認します。テスト先はハードリンクを作成できるローカルドライブを使ってください。実際のドライバーで試す手順は [Windows フォルダー共有](USAGE.md#windows-フォルダー共有)を参照してください。

## 配布 ZIP と GitHub Actions

Release ビルド後にリポジトリのルートで実行します。

```powershell
& ./.github/scripts/New-ReleaseArchive.ps1 -BuildDirectory build/windows-x64-sdl/Release -Destination out
```

`out` に `ace68k-<version>-windows-x64.zip` と、その SHA-256 を記録した `.zip.sha256` が生成されます。ZIP には `ace68k.exe`、`SDL3.dll`、日英の README・使い方・ビルド手順・第三者通知、各ライセンス文書が入ります。ROM やディスクイメージは利用者が別途用意します。 [第三者ソフトウェアの通知](../THIRD_PARTY_NOTICES.md)

GitHub Actions の **Windows x64** は、ブランチへの push、プルリクエスト、手動実行で起動します。SDL3 SDK の SHA-256 を検証し、Release ビルドと CTest の成功後に ZIP とチェックサムを `ace68k-windows-x64` アーティファクトへ保存します。実行結果の **Artifacts** から取得できます。

## GitHub Releases への公開

1. `CMakeLists.txt` の `project()` に公開するバージョンを設定し、そのコミットをブランチに push します。
2. 同じコミットの **Windows x64** が成功し、`ace68k-windows-x64` アーティファクトが取得できることを確認します。
3. そのコミットに `vX.Y.Z` タグを付けて push します。たとえばバージョンが `1.0.0` なら `v1.0.0` です。

タグで起動する **Publish Windows release** は、タグと同じコミットの成功済みブランチ CI から ZIP とチェックサムを取得します。SHA-256 と ZIP 内の `ace68k.exe` の製品バージョンを照合してから、両ファイルを GitHub Releases に登録します。対応する成果物が期限切れの場合は、タグの公開ワークフローを再実行する前に、同じコミットのブランチ CI を再実行して成果物を作成してください。

リリース本文には `.github/release-notes/vX.Y.Z.md` を使用します。タグ用のファイルがない場合は、日英の `.github/release-notes/default.md` が使われます。

## English

### Build on Windows x64

Install Visual Studio 2026 with Desktop development with C++, a Windows SDK, and CMake 4.2 or later. Extract the official SDL3 VC package `SDL3-devel-3.4.20-VC.zip` and use the SDK's `cmake` directory. Run the following in PowerShell from the root of the public repository. [SDL3 3.4.20](https://github.com/libsdl-org/SDL/releases/tag/release-3.4.20)

```powershell
$sdl = 'C:\SDK\SDL3-3.4.20\cmake'
cmake --preset windows-x64-sdl "-DSDL3_DIR=$sdl"
cmake --build --preset windows-x64-sdl -- /nr:false
ctest --preset windows-x64-sdl
& .\build\windows-x64-sdl\Release\ace68k.exe --help | Out-String
```

The executable, SDL3 DLL, and license texts for SDL3 and nlohmann/json are placed in `build/windows-x64-sdl/Release`. See [Usage](USAGE.md#english) for the ROMs needed to run the emulator. Install the [Microsoft Visual C++ Redistributable for x64](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist/) if the runtime is missing on the target machine.

The build and bundled CTest suite require no ROMs or disk images. To build the core and headless tracing tool, use the `windows-x64` preset for configure, build, and test. This configuration needs no `SDL3_DIR`.

Use `--until-ms MSEC` with `ace68k_trace.exe` to stop at the requested virtual time after guest startup. Combine it with `--frame` to save the latest completed video frame at that point. The instruction limit still applies, and the tool reports an error if it reaches that limit before the requested time.

Run `ctest --preset windows-x64-sdl -R windrv` to check the sharing port and file operations in a temporary folder under `local` in the build directory. Use a local drive that supports hard links for these tests. To try the guest drivers, see [Windows folder sharing](USAGE.md#windows-folder-sharing).

### Distribution ZIP and GitHub Actions

Run this command from the repository root after building Release.

```powershell
& ./.github/scripts/New-ReleaseArchive.ps1 -BuildDirectory build/windows-x64-sdl/Release -Destination out
```

The script creates `ace68k-<version>-windows-x64.zip` and its `.zip.sha256` checksum in `out`. The ZIP contains `ace68k.exe`, `SDL3.dll`, the bilingual README, usage guide, build guide and third-party notices, and the license texts. Supply your own ROMs and disk images. [Third-party notices](../THIRD_PARTY_NOTICES.md#english)

The **Windows x64** GitHub Actions workflow runs on branch pushes, pull requests, and manual runs. It verifies the SDL3 SDK's SHA-256 and uploads the ZIP and checksum as `ace68k-windows-x64` after the Release build and CTest pass. Download the artifact from **Artifacts** on the workflow run page.

### Publish on GitHub Releases

1. Set the release version in `project()` in `CMakeLists.txt` and push the commit to a branch.
2. Wait for **Windows x64** to succeed on that commit and confirm that the `ace68k-windows-x64` artifact is available.
3. Tag that commit with `vX.Y.Z` and push the tag. For example, tag version `1.0.0` as `v1.0.0`.

The tag triggers **Publish Windows release**, which downloads the ZIP and checksum from a successful branch CI run for the tagged commit. It verifies the SHA-256 and checks the product version of `ace68k.exe` inside the ZIP against the tag before publishing both files on GitHub Releases. If the matching artifact has expired, rerun branch CI for the same commit to regenerate the artifact before rerunning the tag workflow.

Release notes come from `.github/release-notes/vX.Y.Z.md`. When there is no file for the tag, the workflow uses the bilingual `.github/release-notes/default.md`.
