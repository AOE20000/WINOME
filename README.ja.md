<div align="center">

# WINOME

**GTK4 でネイティブ構築された Windows 向け GNOME デスクトップ環境**

<p>
  <img alt="Platform" src="https://img.shields.io/badge/Platform-Windows%2010%2F11%20x64-3584e4?style=flat" />
  <img alt="GTK4" src="https://img.shields.io/badge/GTK-4-4a86cf?style=flat&logo=gtk&logoColor=white" />
  <img alt="libadwaita" src="https://img.shields.io/badge/UI-libadwaita-3584e4?style=flat&logo=gnome&logoColor=white" />
  <a href="LICENSE"><img alt="License" src="https://img.shields.io/github/license/AOE20000/WINOME?style=flat&color=2ec27e" /></a>
  <a href="https://github.com/AOE20000/WINOME/releases"><img alt="Release" src="https://img.shields.io/github/v/release/AOE20000/WINOME?style=flat&include_prereleases&color=1c71d8" /></a>
</p>

<p>
  <a href="README.md">简体中文</a> | <a href="README.en.md">English</a> | <strong>日本語</strong>
</p>

<img width="100%" alt="WINOME デスクトップとアクティビティオーバービューの画面" src="docs/最新状态.png" />

</div>

---

## 主なショートカット

| キー / ジェスチャー | 動作 |
|---|---|
| <kbd>Win</kbd> / 左上ホットコーナー | GNOME オーバービューを開く |
| <kbd>Win</kbd> × 2（550ms 以内にダブルタップ） | アプリグリッドを開く |
| <kbd>Win</kbd> + <kbd>Tab</kbd> / <kbd>Ctrl</kbd> + <kbd>Esc</kbd> | Windows スタートメニューを開く |
| <kbd>Win</kbd> + <kbd>PgUp</kbd> / <kbd>PgDn</kbd> | 前 / 次のワークスペースへ切り替え |
| <kbd>Win</kbd> + <kbd>Shift</kbd> + <kbd>PgUp</kbd> / <kbd>PgDn</kbd> | 現在のウィンドウを隣接するワークスペースへ移動して追従 |
| <kbd>Alt</kbd> + <kbd>F2</kbd> | 独立した GNOME 実行ダイアログを開く（<kbd>Ctrl</kbd> + <kbd>Enter</kbd> でターミナルを最前面起動；`r` / `restart` / `rt` / `reload` / `quit` / `debugexit` / `settings`、開発者モードでは `lg` に対応） |
| <kbd>Win</kbd> + <kbd>X</kbd> | 既定では Windows ネイティブメニューを透過（設定から GNOME 風メニューを有効化可能） |
| <kbd>Shift</kbd> + ホイール / 2本指スワイプ（オーバービュー内） | マルチモニターのワークスペースをプレビューし、クリックでウィンドウを現在の画面へ移動 |

> すべての WINOME グローバルショートカットは **設定 → キーボードと入力メソッド → ショートカットの表示とカスタマイズ** から変更・無効化・リセットできます（<kbd>Ctrl</kbd>+<kbd>Win</kbd>+<kbd>Alt</kbd>+<kbd>K</kbd> の緊急復帰終了は内蔵保護キーとして維持されます）。

---

## ソースからのビルド

動作・ビルド環境：Windows 10/11 x64 + **MSYS2 UCRT64**（GTK4、libadwaita、GCC、Meson、Ninja、Python 3）。詳細な手順と既知のビルド問題については [開発環境・ビルドガイド](docs/build-and-env.md) を参照してください。

```bash
./build.sh release                      # リリースビルド（LTO + NDEBUG -> build-release/bin/）
./build.sh test                         # デフォルトのテストビルド（debugoptimized -> build/bin/、実行中のタイムスタンプ版自動ホットスワップ対応）
meson test -C build --print-errorlogs   # ユニットテストの実行
./package.sh                            # ポータブル版パッケージを生成（dist/WINOME-win64-portable.zip）
```

---

## ディレクトリ構成とドキュメント

```text
.
├── src/        # GTK4 デスクトップシェル（winome.exe：トップバー、オーバービュー、ダイアログ、プラグインホスト、DEV モジュールエンジン、IPC）
├── settings/   # GNOME 設定（winome-settings.exe：Medium IL、GTK4 + libadwaita）
├── fonts/      # プロセス間分離フォントライブラリ（libwinome-fonts：既定は Windows 標準フォント、Adwaita Sans 選択可）
├── i18n/       # 国際化静的ライブラリ（libwinome-i18n、シェルと設定で共有）
├── worker/     # バックグラウンドプロセス（winome-worker.exe：システム状態、エクスプローラー連携、メディア索引、共有サービス）
├── ctl/        # CLI ツール（winome-ctl.exe：状態確認、デバッグコマンド、バックグラウンドサービス直結）
├── st-compat/  # GNOME St CSS スタイル解析エンジン
├── tests/      # ユニットテスト、設定スモーク／ライセンスゲート、CSS 変換テスト
├── tools/      # CSS 変換・検査、バージョン同期、ホットスワップ、アイドル起床率計測スクリプト
├── examples/   # プラグインサンプル（sysmon-sample）
├── docs/       # 技術ドキュメントとプロジェクト公式サイト（静的サイト）
├── extracted/  # 上流 GNOME Shell のスタイルおよびアルゴリズム参照
├── build.sh    # マルチ構成ビルドスクリプト（release / test / debug、build*/bin/ へ統一出力）
└── package.sh  # ポータブル版パッケージ作成スクリプト
```

ドキュメント一覧は [**docs/README.md**](docs/README.md)（中国語）を参照してください：

| ドキュメント | 内容 |
|---|---|
| [開発環境・ビルドガイド](docs/build-and-env.md) | MSYS2 UCRT64 環境構築、ビルド・パッケージ化、バージョン同期、アイドル起床率テスト |
| [システムアーキテクチャ](docs/architecture.md) | 起動・自己修復フロー、バックグラウンド分離と共有サービス、アクティビティオーバービュー、マルチモニター設計 |
| [テーマ・UI 仕様](docs/theme-and-ui.md) | 上流 GNOME テーマのデュアル CSS パイプライン、ビルド時スタイル検査、アニメーション規約 |
| [開発者チャネルとデバッグ](docs/dev-channel.md) | 開発者モード、Looking Glass、`winome-ctl` プロトコル、自動テスト |
| [プラグイン開発ガイド](docs/plugin-development.md) | サードパーティ製プラグイン・拡張機能の開発手順（スロット、ウィジェット、折りたたみメニュー、ホストイベント） |
| [技術的制約と注意点](docs/pitfalls.md) | Win32 / GTK4 / GCC LTO における設計制約と既知の落とし穴 |
| [長期ロードマップ](docs/long-term-plan.md) | 今後の機能計画と長期ロードマップ |

---

## ライセンス

本プロジェクトは **`GPL-2.0-only`** の下で公開されています。詳細は [LICENSE](LICENSE) および [THIRD-PARTY-NOTICES](THIRD-PARTY-NOTICES) をご覧ください。

## 謝辞

- [GNOME Shell](https://gitlab.gnome.org/GNOME/gnome-shell)
- [WinOverview](https://github.com/valinet/WinOverview)
- [Seelen-UI](https://github.com/eythaann/Seelen-UI)
- [WinRust](https://github.com/Lemxy/WinRust)
