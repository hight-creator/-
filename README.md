# QRLite

超軽量のQR/バーコードリーダー(Android 4.4以降)。

- 旧カメラAPI(`android.hardware.Camera`)でプレビュー表示し、フレームをZXingで解析
- 録画機能(MediaRecorder / CamcorderProfile)を使わないので `media_profile.xml` に依存しない
- 依存ライブラリは ZXing core のみ。R8で圧縮したリリースビルド

## ビルド

1. このフォルダをGitHubリポジトリにpushする
2. Actions → build が自動で走る(手動なら Run workflow)
3. 完了後、Artifacts の `qrlite-apk` から `app-release.apk` をダウンロード
4. 端末に入れる(提供元不明のアプリを許可)

## 画面の見方

- 上: カメラ映像
- 灰色の小さい文字: 使用中のカメラ番号・解像度・フレーム数・解析回数
  (フレーム数が増えなければ、ROM側がフレームを返していません)
- 白い文字: 読み取り結果(種類と中身)
- ボタン: 前/背面の切替、結果のコピー

## 今後(動画)

`MainActivity` のカメラ処理とは別に録画用クラスを足す想定。
標準の録画設定が使えない場合は、解像度・ビットレートを直接指定する方式にする。
