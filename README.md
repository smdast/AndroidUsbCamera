# Android USBカメラ・マイク

[ダウンロードと使い方](https://smdast.github.io/AndroidUsbCamera/)　·　[リリース一覧](https://github.com/smdast/AndroidUsbCamera/releases)　·　[不具合の報告](https://github.com/smdast/AndroidUsbCamera/issues)

![スマホの映像をPCで受信するイメージ](docs/devices.svg)

## v0.9 プレビュー版

同じWi-FiまたはUSBテザリングで、Android 10以降のカメラ・マイクをWindows 11 x64で利用できます。どちらも開発者向けオプション、USBデバッグ、Android SDKの準備は不要です。

Windows用MSIは発行元の電子署名がありません。[SHA-256の一覧](https://github.com/smdast/AndroidUsbCamera/releases/download/v0.9/SHA256SUMS.txt)でファイルを確認できます。Androidの公開版は専用の鍵で署名しています。開発用APKとは署名が異なり、開発用からの移行時にはアプリの削除と再登録が必要です。

## 最初に使うとき

1. Windowsで [Windows用インストーラー](https://github.com/smdast/AndroidUsbCamera/releases/download/v0.9/AndroidUsbCamera-Setup-v0.9.msi) を開き、管理者権限を承認します。スタートから **Android USBカメラ** を起動します。更新するときは、事前に通知領域から旧版と、カメラを使用中のアプリを終了してください。
2. Androidに [Android用APK](https://github.com/smdast/AndroidUsbCamera/releases/download/v0.9/AndroidUsbCamera-v0.9.apk) をインストールします。APKを直接開くときは、開いたアプリにインストール許可を求められることがあります。
3. スマホのマイクも使う場合は、Windowsの **マイク設定** で確認します。未導入なら同梱のVB-CABLEのセットアップを開き、**Install Driver** を押してPCを再起動します。導入済みの場合は再インストールしません。カメラだけならこの手順を省けます。
4. Androidで **Wi-Fi** または **USB共有** を選び、**配信を開始** を押します。カメラの使用を許可します。音声も送る場合はマイクを、PCからの開始を使う場合は通知を許可してください。
5. Windowsに表示された端末を選び、**登録して開始** を押します。PCとAndroidの8桁が一致する場合だけ、Androidで **数字が一致したので許可** を押します。操作していないときや番号が違うときは中止してください。既に登録してあるPCの場合は **配信を開始** を押すだけです。
6. 通話アプリでカメラに **Android USB Camera (Windows Virtual Camera)**、マイクに **CABLE Output** を選びます。仮想マイクが開けない場合やAndroidでマイク権限を許可しなかった場合は映像だけを送ります。権限を後から変更するにはAndroidの設定でこのアプリの権限を開きます。

### 接続の選び方

- **Wi-Fi** はPCとスマホを同じ信頼できる家庭内ネットワークにつなぎます。ゲストWi-Fiなど端末間の通信を禁止している環境では使えません。
- **USB共有** はデータ通信対応ケーブルでPCとつなぎ、Androidの設定で **USBテザリング** をオンにします。Galaxyでは「接続 → テザリング」付近にあります。スマホの回線がPCの他の通信にも使われる場合があります。契約上の制限や追加料金を確認し、使わないときはオフにしてください。[Androidの手順](https://support.google.com/android/answer/9059108?hl=ja-jp)
- Windows側ではどちらも通常の画面で自動検出します。表示されなければAndroidの待受中に表示されたIPをWindowsに入力して **IPで検索** を押します。**一覧を更新** で自動検出へ戻ります。USBのネットワークがWindowsに現れない場合はUSBテザリングをオフにしてからオンに戻し、Androidで待受を開始し直してください。
- **PCからの開始を許可** をAndroidで押すと、通知を表示しながら登録済みPCからの開始を待ちます。画面オフ中も開始できます。ネットワークやIPが変わったときはAndroidで待受をやり直します。
- **ADB** は従来のUSBデバッグ接続専用です。Windowsで **ADBに切替** を押した場合だけ[Platform-Tools](https://developer.android.com/tools/releases/platform-tools)とUSBデバッグが必要です。AndroidでADBを選んで配信を開始し、初回はWindowsで8桁を入力します。従来のADB登録は同じPCでWi-FiとUSB共有にも使えます。ネットワークから初めて登録した後にADBへ移る場合はUSB端末の再登録が必要です。

Androidの通知またはアプリから、PCの開始許可を終了できます。待機中はカメラとマイクを開きません。Windowsで停止したり使用中の接続が切れたりすると、配信は止まり、Androidは許可中であれば待機に戻ります。Androidの再起動やアプリの強制停止後は、端末で「PCからの開始を許可」を押し直します。別のPCを使う場合は、停止中にAndroidで「PC登録を解除」を押してから、新しいコードで登録し直します。

Windowsの窓を×で閉じたり最小化したりすると、通知領域に常駐し、受信した映像と音声を供給し続けます。通知領域のアイコンからウィンドウを開く、配信を停止する、アプリを終了する、の各操作を選べます。アイコンが見えない場合は通知領域の▲を開いてください。

新しい接続方法を使うにはAndroidとWindowsの両方をv0.9に更新してください。以前のペアリングと品質設定を引き継げます。

## 画質・音質とカメラ

- **画質・音質設定 → 受信バッファ** で60（標準）／120／200／320／500 msを選べます。大きくすると短時間の受信の乱れに強くなり、遅延が増えます。
- 停止中にWindowsの **画質・音質設定** を開きます。映像は640×480、1280×720、1920×1080、15または30 fps、H.264の1〜16 Mbpsから選べます。1080pで試す場合は30 fps・12 Mbpsから始め、必要に応じて16 Mbpsに上げます。Windowsの仮想カメラは720pと1080pを30 fpsで公開します。通話アプリが1080pを選ぶと、端末から受信した1080p映像を縮小せずに渡せます。
- マイクは16／24／48 kHz、モノラルまたはステレオ、16ビットPCMまたは32ビット浮動小数点PCMを選べます。細かい音を残したいときは48 kHz、音声処理「加工を抑える」、音量100%が目安です。端末によって利用できる録音形式と実際のマイク性能が異なります。ステレオを使う場合は、VB-CABLEと利用先アプリもステレオ入力に設定してください。
- 保存した設定は次回の配信で使われます。WindowsアプリはCABLE Inputへ48 kHzで出力します。480pの映像には縦横比に合わせて余白が入ります。
- Windowsの「カメラ」欄で **前面**、**背面（標準）**、または利用できる **広角・超広角・望遠** を選べます。初回は配信を開始すると、Androidが現在の解像度とフレームレートで公開するレンズが表示されます。同じアプリ起動中に同じ端末・画質で配信を始めるときは、停止中にも選べます。映像を切り替えている間もマイク音声を送ります。
- レンズの選択肢はAndroidがCamera2で公開する情報に基づきます。Galaxy S21の検証端末では背面広角と超広角が表示されました。この端末では望遠を個別に選べませんでした。
- カメラ映像は配信中もAndroid画面の向きに合わせて回転します。端末を持ち替えて切り替えるにはAndroidの自動回転を有効にしてください。縦向きの映像は、Windowsの仮想カメラの横長フレームに縦横比を保ったまま表示され、左右に黒い余白が入ります。画面オフ中は最後に取得した向きを使います。

## 動作確認

- Windowsアプリだけでも **出力テスト** を押すと8秒間のカラーバーとテスト音が出ます。Windowsの「カメラ」アプリでカラーバーを、**設定 → システム → サウンド → 入力** で CABLE Output のレベルを確認します。VB-CABLEが入っていない場合もカラーバーは確認できます。
- USBで接続したら、Windowsアプリの受信fpsとマイク入力レベルが動くことを確認します。通話アプリのプレビューで両デバイスを同時に選び、手をたたくなどして映像と音声のタイミングを確認します。30分後にも同じ方法で確認します。
- AndroidでPCからの開始を許可して画面を消し、Windowsの端末一覧から配信を開始します。Windowsの窓を×で閉じ、通知領域から開いたあとも受信fpsとマイク入力が続くことを確認します。
- 配信中にUSBを抜き、黒画面と無音へ1秒以内に切り替わることを確認します。挿し直して接続し、映像と音声が戻ることを確認します。権限拒否、VB-CABLE未導入時の表示も確認します。
- 削除するには受信アプリとカメラを使うアプリを終了し、**設定 → アプリ → インストールされているアプリ → Android USBカメラ → アンインストール** を選びます。

### 確認済みの範囲

- Galaxy S21の登録を維持したまま同じWi-FiとUSBテザリングで自動検出し、どちらも720p映像・マイク音声の同時受信と背面・超広角・広角・前面への切り替えを確認しました。転送にADBは使っていません。実機の更新とテスト操作にはADBを使用しました。
- USB共有でWindowsの音声出力が開けない状態をテスト用に再現し、Androidがマイクを開かずに映像と時刻情報を送る経路を確認しました。VB-CABLEが未導入のPCへの新規ドライバー導入は未検証です。

- 実機はGalaxy S21（Android 15）1台です。初回登録のWindows側の処理はPC内の模擬端末で確認しました。公開用の署名済みAPKでの新規登録、通話アプリでの長時間連続動作、全機種での動作は未確認です。

## ソースからビルド

- **Android** は Android Studioで android フォルダーを開きます。JDK 17以上、Android SDK Platform 36とBuild-Tools 36.0.0が必要です。PowerShellでは android フォルダーから **.\gradlew.bat assembleDebug lintDebug** を実行できます。
- **Windows** は C++デスクトップ開発を含む Visual Studio、CMake 3.24以上、Windows 11 SDKが必要です。x64 Developer PowerShellで、本プロジェクトのトップから **cmake -S windows -B out/windows -A x64** と **cmake --build out/windows --config Release** を実行します。WiX 4を用意して **.\windows\build-installer.ps1 -BuildDirectory .\out\windows\Release** を実行すると、両方のバイナリを含むMSIを作成できます。

- Androidの公開用ビルドは android フォルダーから **.\gradlew.bat assembleRelease lintRelease** を実行し、生成された未署名APKに自分の鍵を使って apksigner で署名します。秘密鍵・パスワード・開発用APKはリポジトリには含めません。
- 配布ページは [docs](docs) にあります。GitHub Pages の公開元は main ブランチの /docs です。

## ネットワークと同梱物

Wi-FiとUSB共有は同じプライベートIPv4サブネットを使用します。Windowsでは通常画面の待機中にUDP 37172で端末を探します。Androidは待受中だけ選択したサブネットからの探索に応答し、選択した端末アドレスのTCP 37173・37174で映像と音声のTLS接続を受け付けます。初回は証明書と両端の乱数から確認番号を作り、Android側での承認を待ちます。再接続では共有鍵と証明書を使って両端を照合します。メディアをファイルやクラウドには保存しません。

VB-CABLE は VB-Audio のドネーションウェアです。提供元は [www.vb-cable.com](https://www.vb-cable.com/) です。寄付やライセンス購入で支援できます。[公式配布ページ](https://vb-audio.com/Cable/) と [企業や組織での配布条件](https://vb-audio.com/Services/licensing.htm) をご確認ください。インストール済みのVB-CABLEドライバーは本アプリの削除後も残ります。

## 実装

AndroidはCamera2とMediaCodecでH.264映像を取得し、AudioRecordでマイクのPCMを取得します。Androidがフレームごとに画面に合わせた回転を伝え、Windowsが仮想カメラへ出力する画像を回転します。手動で開始したフォアグラウンドサービスが、画面オフ中も配信を維持します。ADBはUSB上に映像と音声の接続を1本ずつ開きます。初回登録で共有したキーはAndroidのアプリ内領域とWindowsの資格情報マネージャーに保存され、再接続ではキーを送り直さずに登録を照合します。送信データには取得時刻と連番を含めています。

Windowsは Media Foundation で映像をNV12にデコードし、COMの仮想カメラソースへ名前付きパイプで渡します。WASAPIはCABLE Inputへ音声を書き込みます。音声の再生予定時刻を基準に映像を選びます。VB-CABLEの標準パッケージを変更せず同梱し、利用者が選んだときだけ公式セットアップを開きます。カメラソースの実装は [Microsoft Virtual Cameraサンプル](https://github.com/microsoft/Windows-Camera/tree/626f8b19c5f367602f2e89c6b314573d3776c9df/Samples/VirtualCamera) を参照しています。ライセンスは THIRD-PARTY-NOTICES.txt に記載しています。
