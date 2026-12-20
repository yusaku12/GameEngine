# ビルドとリポジトリ構成

エンジンが対応する構成は **Debug x64** と **Release x64** のみです。Visual Studio
2026 C++ ツール (v145)、Windows SDK、Autodesk FBX SDK 2020.3.9 を使用してください。
同梱された DirectXTex プロジェクトは、上流のプロジェクトファイルを編集せず、
エンジンで選択したツールセットを使ってビルドされます。
別の SDK の場所を選ぶには、`FBXSDKRoot` を MSBuild プロパティとして渡します。

Visual Studio Developer PowerShell からビルドします。

```powershell
MSBuild .\GameEngine.sln /m /p:Configuration=Debug /p:Platform=x64
MSBuild .\GameEngine.sln /m /p:Configuration=Release /p:Platform=x64
```

## FidelityFX SDK と FSR 3 Upscaling

DirectX 12 の FSR 3 Upscaling には FidelityFX SDK 2.4.0 が必要です。初回ビルド前に、
リポジトリのルートから次のスクリプトを実行して公式 SDK アーカイブを
`Build\FidelityFX-SDK` へ展開してください。

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\Tools\Graphics\install_fidelityfx.ps1
```

Debug/Release のビルドは SDK のヘッダーと DX12 ランタイム DLL を確認します。
ビルド後、署名済み `amd_fidelityfx_loader_dx12.dll` と
`amd_fidelityfx_upscaler_dx12.dll`、SDK のライセンス文書が実行ファイルの隣へコピーされます。
SDK と署名済みバイナリのライセンス条件に従ってください。SDK を別の場所へ配置する場合は
MSBuild の `FidelityFXSdkRoot` プロパティでルートを指定できます。

実行時は Renderer の FSR 3 Upscaling を有効にし、Quality、Balanced、Performance、
Ultra Performance から品質を選択します。FSR は Deferred Rendering と全画面の透視投影
カメラを必要とし、使用中は内蔵 Temporal AA を無効にして SDK のレンダー解像度、
ジッター、モーションベクターを使います。Forward Rendering、正投影カメラ、
部分ビューポートでは使用できません。

Game ビューのリサイズ要求は次フレームでリソースへ反映し、現在フレームの表示用
ビューポートには実際に確保済みの画像寸法を使用します。Play 開始・停止やドッキングで
表示サイズが変わっても、FSR 出力と表示先を同じ寸法で扱います。FSR のフレーム時間には
シミュレーション停止中も進む実時間を使用し、SDK の警告・エラー本文もログへ記録します。

### CACAO（環境遮蔽）

CACAO は SDK 2.4.0 の配布対象ではないため、公式 FidelityFX SDK 1.1.4 の
CACAO 1.4.0 と DX12 バックエンドを `Build\FidelityFX-CACAO-SDK` に分離して使用します。
FSR の SDK や DLL は置き換えません。初回のエンジンビルドでは
`Tools\Graphics\install_cacao.ps1` を自動実行し、CACAO・SPD・DoF・SSSR と
Denoiser のシェーダーと静的ライブラリを現在の構成でビルドします。
Visual Studio 2026 と同梱 CMake、インターネット接続が必要です。
手動で準備する場合は次のコマンドを実行してください。

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\Tools\Graphics\install_cacao.ps1 -Configuration Debug
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\Tools\Graphics\install_cacao.ps1 -Configuration Release
```

Renderer Statistics の **CACAO Ambient Occlusion** で有効化します。初期値は OFF です。
**CACAO Quality** は Lowest → Low → Medium → High → **Highest (Adaptive)** の順に高画質です。
初期設定は Highest、Radius は 1.2 ワールド単位、Strength は 1.0 です。
Radius は遮蔽の半径、Strength は遮蔽の強さを調整し、Strength = 0 では遮蔽しません。
設定は Renderer の実行時設定で、シーンには保存されません。

CACAO は現在の内部レンダー解像度の深度から幾何法線を再構築し、ネイティブ解像度で計算します。
FSR を使用中はアップスケール前の解像度です。マテリアル AO と掛け合わせ、
不透明物・アルファテスト物の環境光だけに適用します。直接光・発光・空・透明物は暗くしません。
**G-Buffer View → CACAO** では、白が非遮蔽、黒が遮蔽のデバッグ表示になります
（既存の制約により G-Buffer 表示の切替時は FSR を OFF にしてください）。

Deferred Rendering の全画面透視投影カメラで有効です。Forward、正投影、
部分ビューポート、内部解像度が 16×16 未満の場合は適用せず、UI に条件を表示します。
ON/OFF や解像度変更によるコンテキストの解放・再作成は GPU の完了を待って行います。
現在フレームの設定は UI 描画前に確定するため、操作は次フレームから反映されます。
ビルド時に SDK ライセンスを実行ファイルの隣へコピーします。CACAO は静的リンクされ、
追加の実行時 DLL は必要ありません。

### SSSR（スクリーンスペース反射）

反射を受けるオブジェクトの Model Renderer または Terrain で **Receive SSSR** を ON にします。
初期値は OFF で、設定はシーン・Prefab と Play 時の複製に引き継がれます。
チェック対象は反射される物体ではなく、反射を表示する面です。
Terrain の設定は地表に適用し、散布した Vegetation には適用しません。

Deferred Rendering の全画面透視投影カメラで、不透明・アルファテスト面に適用します。
内部レンダー解像度が 128×128 未満の場合や Forward、正投影、部分ビューポート、
G-Buffer デバッグ表示では適用しません。透明物は反射の受信対象や画面内反射の入力に含まれません。
画面外・遮蔽部分は画面情報から反射できないため環境マップにフォールバックします。
粗さの高い面では従来の環境反射を維持します。カメラの切替や解像度変更、
受信対象の変更、環境マップ回転時には GPU の完了を待って反射履歴を再作成します。

### SPD（深度ピラミッド生成）

FidelityFX SPD 2.2 を、**GPU Occlusion Culling** の Hi-Z 生成に使用します。
この設定は既定で ON のため、色描画の遮蔽判定が有効なフレームで自動的に動作します。
画質エフェクトではなく、従来 Mip ごとに実行していた深度の縮小処理をまとめる最適化です。
深度のコピー・パディングに 1 Dispatch、その後の対応範囲内の全 Mip 生成に
SPD の 1 Dispatch を使用します。Bloom や自動露出のフィルターは変更しません。

自動露出への追加適用も比較しましたが、対数輝度計算を含む一括縮小と、
既存の初段を残した後段縮小のどちらも、検証環境では従来経路より GPU 時間が増えたため
採用していません。Dispatch 数の減少だけでは高速化と判断しません。
Bloom は閾値処理・Karis 重み付け・Gaussian フィルターを含むため、SPD の平均値縮小には
置換しません。読み込み時の静的テクスチャ Mip 生成も、毎フレームの GPU 処理ではないため維持します。

CACAO と同じ SDK 1.1.4・DX12 バックエンドを共有し、SPD の静的ライブラリも
同じ導入スクリプトでビルドします。SDK の追加ダウンロードや実行時 DLL は不要です。
現在の接続先は R32_FLOAT・FP32 の最大値フィルターです。標準 Z の最遠深度を保持し、
入力深度の非有限値と画像外を 1（遠平面）にする従来の保守的な遮蔽判定を維持します。
奇数サイズは従来どおり 2 の累乗へパディングし、最終行・最終列の情報を失いません。

パディング後の最大辺が 64～4096 の場合に SPD で全 Mip を生成し、
それ以外のサイズは既存の逐次生成を使用します。SDK エラーを隠して経路を切り替える
ことはなく、失敗はログと呼び出し元へ伝播します。コンテキストは GPU Fence で
保護されるフレームスロットごとに保持し、解像度変更時も再利用します。
SDK が変更する Descriptor Heap・Root Signature・PSO は後続の遮蔽判定前に再設定します。
SDK 1.1.4 の内部カウンターバッファは、CPU 側の 4-byte stride とシェーダー側の
24-byte 構造体が不一致のため、導入スクリプトがシェーダーを 1 要素 1 カウンターの
4-byte 構造体と対応する要素アクセスへ修正します。バッファ全体のサイズは変更しません。
再実行時は修正済みを確認し、想定外のソース構造なら明示的に失敗させます。

エンジンのコンパイル前に、プロジェクトは PhysX、ozz-animation、DirectXTex をビルドし、
FlatBuffers ヘッダーとコンパイル済みシェーダーを生成します。既存の依存ライブラリや
生成済みヘッダーは不要です。DXC と flatc は `Tools` に用意されています。
コンパイルエラーを回避することはなく、エンジンの警告は引き続きエラーとして扱われます。
PhysX と ozz-animation は内容を追跡するインクリメンタルビルドを使用します。
エンジンのコンパイル前に MSBuild が依存関係のソース／ビルド入力をハッシュし、
必要なライブラリと生成済み CMake プロジェクトを確認します。変更のない依存関係では
PowerShell や CMake を起動しません。DirectXTex は従来どおり MSBuild 独自の
インクリメンタルチェックを使用します。

## ネイティブ依存関係のインクリメンタルビルド

`Tools\Build\NativeDependencies.targets` は、
`Build\GameEngine\x64\<Configuration>\NativeDependencies` 以下に Debug/Release
それぞれの記録を保持します。これらの記録は再生成可能なビルド状態であり、
コミット済みライブラリではありません。また、コンパイル失敗を無視する仕組みでもありません。

- SHA-256 フィンガープリントは、PhysX の `physx` ツリー、ozz の `src`、`include`、
  `extern`、`build-utils`、最上位の CMake 設定、およびエンジンの依存関係スクリプト／
  ターゲットを対象とします。タイムスタンプを戻した場合でも、ファイルの追加・削除・
  内容の変更を検出します。エンジンのみの C++ 編集では依存関係の記録は無効になりません。
- 固定されたサブモジュールのリビジョン変更も既存のリビジョンチェックに反映されるよう、
  ozz の Git HEAD/refs も含めます。無効化されている ozz のテスト／ツール／サンプルの
  ビルドでは、テスト／サンプル／メディアのディレクトリは入力ではありません。
- 構成、ツールセット／SDK の選択、コンパイラ／リンカーのフラグ、CMake、ネイティブ
  ツールのバイナリを追跡します。MSBuild は選択した Visual Studio インスタンス、
  CMake 実行ファイル、VC ツールセットのバージョン、Windows SDK の選択を両スクリプトに
  渡します。`DependencyCMakeExecutable` で別の CMake を明示的に選択できます。
- フィンガープリントまたは CMake キャッシュが変わると、その依存関係の選択中の構成を
  クリーンビルドします。CMake/MSBuild 内部のタイムスタンプチェックだけでは、過去に
  戻されたソースやツールの変更を検出できないため、意図的に保守的な動作としています。
  これによって他の依存関係や別の構成が成功扱いになることはありません。
- スキップする前に、必要なリンク済みライブラリ、CMake キャッシュ、生成スタンプ、
  記録された生成済みプロジェクトがすべて存在することを確認します。出力の削除や
  ビルドツリーのクリーンを検出した場合、古い成功記録を信頼せず復旧します。
- リンク済みライブラリも最後に成功したビルドのものと照合するためハッシュ化します。
  手動で異なるフラグを使ったビルドを含め、アーカイブの置換や破損によって以前の構成の
  成功記録が誤って再利用されることはありません。
- 構成／ビルドと出力確認が成功した後にのみ成功記録を書き込みます。ビルドに失敗すると
  その構成の記録を削除し、次回実行時に再試行します。共有 CMake キャッシュの変更は
  両構成で個別に検出されます。依存関係の共有ツリーでは同時に1つだけビルドしてください。

これらのルールを有効化または変更した後の初回ビルドでは依存関係を再ビルドします。
以降、変更のないビルドではフィンガープリントと出力の確認のみを行います。
`Clean` は現在の構成の記録を消去し、`Rebuild` は記録を再作成します。
依存関係を個別に手動ビルドする場合も、既存の
`Tools\Animation\build_ozz.ps1` と `Tools\Physics\build_physx.ps1` を使用できます。
依存関係をクリーンコンパイルするには `-CleanFirst` を渡します。
`.lib` が既に存在するという理由だけで、これらの確認を無効にしないでください。

## シェーダーのインクリメンタルビルド

`Tools\Build\Shaders.targets` は、Terrain とすべてのポストプロセスパスを含む
36個の組み込みシェーダーエントリーポイントの唯一のビルド入口です。ジョブ一覧と
コンパイラオプションは `Tools\Shaders\CompileShaders.ps1` にあります。Debug と Release
ではシェーダーオプションが同一のため、同じバイトコードと記録を共有します。
すべての組み込みシェーダーは事前コンパイルとホットリロードのどちらでも `-O3` を
使用します。デバッグ情報は埋め込まれますが、最適化によりシェーダー
デバッグ時の変数やステップ実行がソースと一致しない場合があります。
Terrain の警告をエラーとして扱うオプションなど、他の設定は変更しません。

- ソリューションに変更がない場合、PowerShell や DXC を起動せず、シェーダー入力、
  DXC バイナリ、記録済み出力をハッシュします。
- 入力が変わると、スクリプトは SHA-256 記録と DXC の `-MD` が出力する実際の推移的
  インクルードを使って、各エントリーポイントを個別に確認します。ソース編集では該当する
  エントリーポイントのみ、インクルード編集ではその利用側のみを再ビルドします。
  タイムスタンプを戻しても内容の変更は隠せません。
- バイトコードの欠落や変更があった場合は、その出力だけを再ビルドします。
  エントリーごとの記録が欠落している場合は再生成します。ファイルの追加／削除は
  インクルード解決に影響する可能性があるため、保守的に全エントリーを無効化します。
  DXC やスクリプトの変更も全エントリーを無効化します。
- 公開前にバイトコードを一時ファイルへコンパイルします。コンパイラエラーが発生した
  場合はビルドを失敗させ、そのエントリーの成功記録を削除します。以前のバイトコードは
  古い生成物として残しますが、成功したビルドの代替としては扱いません。
- 記録は `Assets\Shaders\Compiled\.build` に保存されます。同じインクリメンタル動作を
  手動で行うには `Tools\Shaders\CompileShaders.bat` を使用し、全エントリーをコンパイル
  するには `-Force` を追加します。`CleanShaderCache.bat` はバイトコードと記録を削除する
  ため、次回ビルドですべてのシェーダーを再コンパイルします。通常の C++ の
  Clean/Rebuild では、変更のない構成共通のシェーダー生成物は破棄されません。

出力を共有するため、シェーダーのビルドは同時に1つだけ実行してください。
ランタイムのホットリロードとカスタムポストプロセスシェーダーのコンパイル方法は
変更されていません。状態ファイルの JSON が無効な場合はエラーとして報告します。
再生成するには `-Force` を使うか、該当する記録を削除するか、シェーダーキャッシュを
クリーンしてください。

## プリコンパイル済みヘッダーとエンジン依存関係

`Source\Pch.h` に含めるのは、安定した STL、Windows/DirectX SDK、同梱 spdlog の
ヘッダーのみです。間接的なものも含め、エンジン機能のヘッダーを含めてはいけません。
特に `Core\Core.h`、GameObject/Component、Scene、Prefab、input、time、job-system の
ヘッダーを PCH から除外してください。これらを変更した際は、エンジンの全翻訳単位ではなく
利用側のみを再ビルドするようにします。

- エンジンの `.cpp` ファイルでは `#include "Pch.h"` を先頭に置き、その後に実装対象の
  ヘッダーと、使用する API の依存関係を明示的に含めます。
- エンジンのヘッダーは宣言、インライン実装、マクロの各依存関係を自らインクルードします。
  実装で定義が不要な非所有の不完全型には、前方宣言を優先してください。無関係な `.cpp`
  のインクルードや、以前の Core 一括ヘッダーからエンジン型が提供されることを前提にしないでください。
- `Core\Core.h` は、基盤 API 全体を必要とするクライアント向けの任意利用の便利ヘッダーです。
  エンジン実装ファイルでは個別のヘッダーを使用してください。将来 API を一括ヘッダーに
  追加しても、PCH が無効にならないようにします。
- コンパイラ設定、ABI、ランタイム動作、Debug/Release の構成選択に変更はありません。
  PCH/STL/SDK の変更では引き続き PCH 利用側全体を再ビルドします。この変更は機能ヘッダー
  編集時の再ビルド範囲を縮小するもので、クリーンビルドの高速化を保証するものではありません。

## リポジトリのディレクトリ

- `Source`: 公開拡張 API を含む、エンジンとエディターの C++ ソース。
- `Game`: ゲーム固有の C++ ソース。`Game.vcxproj` で静的ライブラリにビルドします。
- `Assets`: 制作用アセットと HLSL ソース。Scene、Prefab、Model を保持します。
- `Schemas`: 正式な FlatBuffers スキーマ。
- `Library`: サードパーティのソースとライセンス。上流のビルドスクリプト、テスト、
  ドキュメント、サンプルデータをエンジン生成の不要物として扱わないでください。
- `Tools`: 依存関係のビルドとオフラインのアセット生成。
- `Build`: 再生成可能な依存関係の出力とエンジンの中間ファイル。
  エンジン中間ファイルは `Build\GameEngine\x64\<Configuration>`、ゲームライブラリと
  中間ファイルは `Build\Game\x64\<Configuration>` にあります。
- `Generated\FlatBuffers`: 再生成可能なヘッダー。手動で編集しないでください。
- `x64\<Configuration>`: 実行ファイル、ランタイム DLL、デバッグシンボル。
- `Config`、`Log`、`.vs`: ローカルのエディター設定、ログ、IDE キャッシュ。
  設定は保持してください。IDE が使用中のキャッシュを削除しないでください。

### 生成物のクリーンアップ範囲

`Build` 以下で有効なビルドディレクトリには `Game`、`GameEngine`、`PhysX`、`ozz-animation` があります。
インクリメンタルビルド用にこれらを保持し、`Generated\FlatBuffers`、
`Assets\Shaders\Compiled`、実行ファイルの各ディレクトリも残します。
`x64\<Configuration>` には `GameEngine.exe`、その `.pdb`、`libfbxsdk.dll` を保持してください。

廃止されたエンジン検証スイートが残したのは、保守対象のソースやランタイムアセットではなく、
ローカル限定の出力です。該当するのは `Build\RenderingBaseline-*`、
`Build\Terrain*Validation-*`、`Build\source-layout-before-*`、
`Build\source-layout-after-*`、`Build\Tests` です。これらの過去のディレクトリと
ルート直下のビルド／プローブログは削除済みです。削除したスイートに由来する孤立した
`*Validation.obj` ファイルもエンジン中間ディレクトリから削除済みですが、プロジェクトの
コンパイル項目に対応するオブジェクトファイルは削除しないでください。

古い組み込み出力 `Deferred_psComposite_ps.cso`、
`Occlusion_vsMain_vs.cso`、`PostProcessValidation_psCustomGain_ps.cso`、
`PostProcessValidation_psScale_ps.cso` は生成も使用もされなくなったため、削除済みです。
現在の32個の組み込み出力とカスタムシェーダーのディレクトリは保持されています。
ファイル名がソース中にリテラルとして存在しないという理由だけで、カスタムシェーダーや
アセットが未使用と判断しないでください。

エンジンソース、`Core\Core.h` のような任意利用の公開 API、制作アセット、互換性用 reader、
設定、サードパーティのソース／ライセンス、ベンダーのサンプル／テストは生成物の不要物では
ありません。現在呼び出されていない公開 API も、クライアントや将来のコンポーネントが
利用する可能性があります。削除前に参照先と本来の所有者を確認してください。
Ignored または untracked であることだけを削除の根拠にしてはいけません。対象を特定して
調査し、junction を避け、リポジトリ全体や使用中の IDE キャッシュを一括クリーンしないでください。

登録済みサブモジュールは `git submodule update --init --recursive` で初期化します。
現在のローカル PhysX、ImGui、spdlog のチェックアウトには、親リポジトリに登録されていない
必須ファイルも含まれています。また ImGui と spdlog にはローカル変更があります。
これらは意図的に保持されています。依存ソースと変更を別途用意するまでは、新規 clone だけで
ビルド可能な状態にはなりません。

## Source の構成

```text
Source\
  Main.cpp, Pch.cpp, Pch.h       プロセスのエントリーポイントとプリコンパイル済みヘッダー
  Core\                        エンジン共通の基盤
    GameObject\                Component/Behaviour の基底 API、レジストリ、オブジェクト所有権
    Scene\, Prefab\            Scene と Prefab のライフタイム／永続化
    Serialization\             共通シリアライズ基盤
    System\                    Window、ダイアログ、起動、Play/Runtime の統括
    ...                        コンテナー、入力、ログ、数学、スレッド、時間
  Components\                  GameObject にアタッチする実装のみ
    Animation\                 Animator
    Audio\                     Audio source と listener
    Rendering\                 Camera、light、model renderer、post-process volume
    Physics\
      Character\               キャラクターコントローラーと移動
      Collider\                Collider の基底型と具体的な形状
      Joint\                   Joint
      Rigidbody\               Rigidbody
    Terrain\                   Terrain コンポーネント
    Transform\                 Transform コンポーネント
    UI\                        Canvas、rect transform、image、text、button
  Animation\Runtime\           コンポーネントではないアニメーション評価処理
  Assets\                      機能別のアセットデータ、インポート、マネージャー、シリアライザー
  Audio\                       オーディオのランタイムサービス
  Editor\
    Components\Camera\         エディター専用のフリーカメラコンポーネント
    ImGui\, PostProcess\, Scene\  エディター UI、インスペクター、シーンドキュメント
  Graphics\                    機能別のレンダリングサービスと GPU リソース
    DirectX12\
      Command\                 コマンドリスト、キュー、フェンス
      Culling\                 GPU オクルージョンカリング
      Device\                  D3D12 デバイス
      Diagnostics\             GPU プロファイリングとフレームキャプチャ
      Pipeline\                グラフィックス／コンピュートパイプライン
      Presentation\            スワップチェーン
      Rendering\               D3D12 レンダラーとモデルコマンド記録
      Resource\                リソースとディスクリプター
  Physics\                     Physics ワールド、システム、クエリ、共有データ
    Internal\                  PhysX 変換と共有 physics payload のヘルパー
  Terrain\
    Data\                      Heightmap の保存と画像読み込み
    Generation\                ビルドキュー、ビルド要求、ノイズ、GPU ノイズ、侵食
    Geometry\                  メッシュ生成、チャンク、LOD、サーフェスサンプリング
    Material\                  Terrain レイヤー設定とウェイト
    Serialization\             Terrain マテリアルのシリアライズ
    Vegetation\                植生レシピと配置
  UI\                          ランタイム UI のレイアウトと操作サービス
```

具体的なランタイムコンポーネントは `Source\Components\<Feature>` に配置し、
Physics のように機能内に明確な分類がある場合はサブフォルダーを設けます。
`Component`/`Behaviour` の基底型と登録処理は `Core\GameObject` に置きます。
これらはインフラであり、アタッチ可能な機能実装ではありません。
エディター専用コンポーネントは `Editor\Components\<Feature>` に配置します。

サービス、アセットリソース、レンダリングバックエンドは `Components` に置きません。
無関係なマネージャーやユーティリティを汎用フォルダーにまとめず、`Assets`、`Graphics`、
`Editor` 配下の既存の機能分割を維持してください。明確な責務がある場合に新しい機能
フォルダーを追加し、想定上の機能のために空のフォルダーを作らないでください。

## ゲーム固有Behaviourの追加

ゲーム固有のコードは `Game\` に配置し、`Game.vcxproj` の静的ライブラリにコンパイルします。
`GameEngine.vcxproj` はプロジェクト参照によって同じ構成のライブラリをビルドし、実行ファイルに
リンクします。DLLの動的読み込みやホットリロードには対応していません。エンジン側とゲーム側は
`Tools\Build\CppSettings.props` でコンパイラー設定と依存ヘッダーのパスを共有します。

1. `Engine::Behaviour` を継承し、必要なLifecycleを実装します。ゲーム固有Componentの `.h` と `.cpp` を
   `Game.vcxproj` と `Game.vcxproj.filters` に追加します。
2. `Game\GameComponents.cpp` の `Game::registerComponents` で
   `ComponentRegistry::registerType<型>("一意な登録名", false, false, true)` を呼び、
   戻り値が0の場合は失敗を返します。最後の `true` はLifecycleの実行に必要です。
   この関数はエディター／Runtime起動時にSceneの読み込みより前に呼ばれます。
   静的ライブラリ内の未参照オブジェクトはリンクされないため、静的初期化だけに依存せず、
   この関数から各型の登録を明示的に呼び出してください。
   登録名はSceneとPrefabに保存されるため、既存データの移行なしに変更しないでください。
3. Inspectorで編集する値は `onImGui` に実装し、同じ値を `getPayloadVersion`、
   `serializePayload`、`deserializePayload` で保存・検証・復元します。
   スキーマの追加・変更時はプロジェクトにも追加し、ビルドで生成されるヘッダーを使用します。
   生成処理はゲームライブラリのコンパイル前にも実行されます。
   破損したpayloadや未対応バージョンを拒否し、不正な値で既存設定を上書きしないでください。
4. ビルド後、GameObjectの **Add Component** から登録したComponentを選択します。
   Inspectorで編集した設定はSceneに保存できます。

Scene読み込み時に未登録のComponent型は既存仕様により無視されるため、そのSceneを保存すると
未知のComponentは失われます。ゲーム固有コードを含む実行ファイルを使用し、型名を維持してください。
生成には `Scene::createGameObject`、遅延破棄には `GameObject::destroy` を利用できます。

### GameObject参照

`GameObjectReference` は対象を所有せず、`set` でGameObjectを割り当てます。`get` は対象または
その親が破棄待ちの場合、対象が破棄された場合、未解決の場合に `nullptr` を返します。
戻り値は非所有ポインターであり、取得後に対象が破棄され得る処理をまたいで保持しないでください。
同じGUIDの別インスタンスが後から生成されても自動では再接続されません。

Componentのpayloadには `getGUID` を保存し、復元時に `setGUID` を呼びます。さらに
`Component::resolveObjectReferences` をオーバーライドし、受け取ったマップを `resolve` に渡して
結果を返してください。Scene読込、Play複製、Prefab生成は全対象の生成後にこのフックを呼びます。
Prefab内の対象は生成先のGUIDへ更新されます。解決失敗時はログに記録し、GUIDを保持したまま
実行時参照を解除してfalseを返します。未割り当てGUIDの解決は成功します。
Sceneファイルの読み込みでは同じScene内の参照を解決します。異なるSceneへの永続参照は
Sceneファイルの読込時には解決されません。Componentインスタンス自体の永続参照や、
Inspectorでの汎用参照選択UIは含まれません。

### GameObjectイベント

各GameObjectの `events()` は、そのオブジェクトに限定された型付き同期イベントを提供します。
`subscribe<Event>` は `const Event&` を受け取る関数を登録し、移動専用の
`GameObjectEventConnection` を返します。購読を継続する間はハンドルを保持し、
購読終了時やComponent無効化時は `disconnect` するかハンドルを破棄してください。
受信側をキャプチャする場合は、その寿命より前に購読を解除する必要があります。

`publish` はコピー可能なイベント値のコピーを、通知開始時の購読に登録順で渡します。
通知中の解除は即時に反映され、新規購読は現在の通知には含まれません。入れ子の通知は可能で、
その開始時点の購読を使用します。発行元またはその親が破棄待ちになった場合や発行元が破棄された
場合は残りの通知を中止し、falseを返します。ハンドラーの例外はログに記録し、残りの有効な
ハンドラーを実行した後にfalseを返します。イベント値のポインターや参照先の寿命は呼び出し側が
管理してください。購読と通知は実行時のみで、Scene／Prefabの保存やPlay複製では引き継がれません。
参照とイベントへのアクセスはGameObjectの操作と同様に外部で直列化してください。

次の例のように、Source ルートからの相対パスでインクルードします。
`#include "Components\Physics\Collider\BoxColliderComponent.h"`.
互換性用ヘッダーや機能別の追加インクルード検索パスは不要です。
配置を変更しても、クラス名、コンポーネント登録名、Scene/Prefab payload、
アセットパス、生成済み FlatBuffers ヘッダーは変わりません。

ファイルの追加／移動時は `GameEngine.vcxproj` と `GameEngine.vcxproj.filters` を
同時に更新します。すべての source/header/inl ファイルは明示的に列挙され、
各 Visual Studio フィルターは `Source` を含む実際のディレクトリ構成と一致します。
対応するヘッダーと実装はまとめて配置してください。複数機能にまたがる再編成後は
Debug/Release の両方をビルドします。

# Core のスケジューリングと入力の境界

`JobSystem` は、依存関係が解決済みのジョブのみを実行キューに入れます。
依存待ちのジョブが、別の依存待ちジョブを再帰的に引き受けることはありません。
そのため、依存側より後にキューへ入れた producer が、有効な依存チェーンを進行させられます。
外部依存の完了とキャンセルはワーカーが定期的に確認します。依存関係の循環は引き続き無効です。
ジョブは自身を含むカウンターを待機したり、自身のシステムに対して `waitForAll`、
`initialize`、`finalize` を呼び出したりしてはいけません。

スケジューリング／カウンター／待機処理はスレッドセーフで、公開されるワーカー数は atomic です。
カウンターとキャプチャしたコールバック状態は、投入済みジョブすべてより長く存続させる必要が
あります。スケジューリング時の割り当て失敗は伝播します。`parallelFor` は巻き戻す前に、
投入済みのジョブをすべて join します。ジョブコールバックの失敗はログに記録され、
アカウンティングは完了します。継続処理は従来どおり本体の失敗後も実行されます。
メインスレッドのフレーム更新・描画ジョブの完了待ちは通知で休止し、CPU を空回りさせません。
この待機はジョブを実行しないため、ワーカーや入れ子のジョブ待ちには、引き続き実行可能な
ジョブを処理する `JobSystem::wait` を使用します。

ジョブが保留中の間、`TaskGroup` は変更と重複実行を拒否します。グループ操作には外部同期が
必要です。`wait` はワーカー内を含め、実行可能なジョブの処理を手伝います。破棄時には
キュー済み作業をキャンセルし、実行中の作業を join してからグループの領域を解放します。
渡されたシステムはグループより長く存続する必要があり、タスク自身が所属グループを破棄または
待機してはいけません。並列チャンク内のタスク間でキャンセルが確認された場合、チャンク全体の
完了を待たずに反映されます。

`MainThreadDispatcher` はフレームをまたいでタスクバッファの容量を保持します。
dispatch 中に投稿されたタスクは次回の dispatch で実行されます。`dispatchPending` の
再帰呼び出しは拒否され、ログに記録されます。コールバックの例外は記録されますが、
後続コールバックは破棄されず、dispatch 状態が永続的に有効のままになることもありません。

`String` は、空でない null ソースと未使用容量への範囲指定を拒否し、以前の値を保持して
エラーをログに記録します。文字列リテラルの追加には曖昧さのないオーバーロードがあります。
容量／エンコードの失敗は Debug だけでなく Release でもログに記録されます。
UTF-16 変換は不正なサロゲート列を拒否し、割り当てに失敗した後で結果バッファへ書き込みません。

平滑化フレーム時間は起動時、記録済みサンプルのみを平均します。10サンプル取得後は、
従来どおり直近10フレームの移動平均を維持します。

# コンポーネントの削除

Inspector で任意コンポーネントのヘッダーにある **X** をクリックするか、ヘッダーを右クリックして
**Remove Component** を選択します。削除されるのはそのインスタンスのみです。
Transform を含む必須コンポーネントは削除できません。削除はコンポーネント列挙の完了後に行われ、
既存の disable/destroy ライフサイクルが呼び出されます。その後 Scene または Prefab を保存すると、
更新後のコンポーネント一覧が保存されます。

`GameObject::removeComponent(Component&)` は、追加待ちのものを含め、1つのインスタンスを削除します。
削除要求が成功した後は、その参照を使用しないでください。既存の `removeComponent<T>()` API は
引き続き、その型の全インスタンスを削除します。

# Runtime と Play

## Volumetric Fog

シーンに **Volumetric Fog** コンポーネントを1つ追加します。GameObject のワールド Y 座標が
フォグの基準高度です。Density と Height Falloff で高さによる指数密度を調整し、
Albedo、Emissive、Extinction Scale、Scattering Distribution、Start Distance、
Near Fade In Distance、View Distance、Maximum Opacity を設定できます。距離と高度は
エンジンのワールド単位です。Fog の有効化と設定は Scene／Prefab に保存されます。

Deferred HDR レンダラーで不透明物と Skybox に適用されます。Directional、Point、Spot Light は
それぞれの **Volumetric Scattering Intensity** で寄与を調整できます。Directional Light の
既存シャドウマップが使われる場合は、そのフォグ散乱にもシャドウを適用します。有効な
Volumetric Fog が複数ある場合は最初のものだけを使用します。

この実装は各ピクセルの視線をレイマーチするグローバル高さフォグです。サンプル数を増やすと
品質と GPU 負荷が上がります。Temporal Froxel Reprojection、ローカルな粒子ボリューム、
Point／Spot Light のボリュームシャドウ、Forward／透明描画への適用は未対応です。
Unreal Engine の内部実装や画質・性能との一致を保証するものではありません。

Deferred 照明、雲、フォグはフル解像度の Compute Shader で従来と同じ順序で評価します。
低解像度化や時間的な近似は行わないため、Compute 化だけでの高速化は保証されません。
HDR 照明ターゲットには `R16G16B16A16_FLOAT` の typed UAV store 対応が必要です。

## Sky Atmosphere

GameObject に **Sky Atmosphere** を追加します。そのワールド位置が惑星の中心になります。
**Directional Light** コンポーネントを1つまたは2つ追加し、**Atmosphere Sun
Light** を有効にして、それぞれ異なるインデックス 0 と 1 を割り当てます。
大気の空と太陽円盤を描画するには、カメラの clear mode を **Skybox** に設定します。
このコンポーネントは Rayleigh/Mie 散乱、Mie の異方性と吸収、オゾン吸収、高度別の
スケールハイト、惑星曲率、距離に応じた大気遠近を提供します。キロメートル単位の半径は
**World Units per km** を使って変換されます (メートル基準のワールドでは 1000)。
既定の地球半径を使う場合、ワールド Y=0 の地面に対し、大気の中心を Y=-6,360,000、
カメラを Y=0 のすぐ上に配置します。

大気はトーンマッピング前の Deferred HDR ライティング Compute Shader 内で評価されます。
空と不透明な Deferred ジオメトリに作用しますが、Forward レンダラーや透明マテリアルには
作用しません。有効な Sky Atmosphere コンポーネントのうち最初のものだけを使用し、
各太陽インデックスには一致する有効なライトのうち最初のものを使用します。
両コンポーネントは Scene と Prefab に保存されます。Light payload version 4 のみを読み込みます。
レンダラーは Unreal の事前計算ルックアップ
テクスチャではなく、固定ステップの単一散乱を使用するため、結果やコストは同一ではありません。

## Volumetric Cloud

地面の高さに置いた別の GameObject に **Volumetric Cloud** を追加し、カメラの clear mode を **Skybox**、
レンダラーを Deferred に設定します。GameObject の位置を基準とする水平な雲層を、
トーンマッピング前にレイマーチングします。Base Height と Thickness は km 単位で、
World Units per km は通常 1000 です。Coverage、Density、Noise Scale、Maximum Distance、
View Samples を Inspector で調整できます。設定は Scene と Prefab に保存されます。

雲の形状は手続き的な 3D ノイズで生成されるため、外部テクスチャは不要です。
Sky Atmosphere と Atmosphere Sun Light を設定すると、太陽光の散乱と雲の自己遮蔽を
近似します。不透明物体の深度で雲を遮ります。有効な雲コンポーネントが複数ある場合は
最初のものだけを使用します。水平な雲層は地上視点向けで、惑星曲率、雲から地表への影、
Sky Light の反射、透明物体との深度交差、Forward 描画には対応していません。
大気と雲の合成も近似であり、Unreal Engine と同一の見た目や性能を保証するものではありません。

## Light Shafts

Directional Light の **Light Shafts Bloom** を有効にすると、明るい HDR 画素をライト方向へ
放射状にサンプリングし、Bloom Scale、Bloom Threshold、Bloom Tint で光芒を調整できます。
**Light Shafts Occlusion** は Bloom のレイサンプルを深度バッファに応じて暗くします。設定は Light
コンポーネントとともに Scene／Prefab に保存されます。複数の Directional Light で有効にした
場合は最初のライトだけを使います。

Deferred レンダラーのトーンマッピング前に半解像度の Compute Shader で適用されます。
1出力画素あたり64回の色サンプルを行い、Bloom が有効で Occlusion も有効な場合は深度を参照する
画面空間効果です。一時画像には RGBA16F typed UAV store の対応が必要です。Occlusion 有効時、
深度の画素微分が描画範囲の外側に依存する画面端は Pixel Shader で補完します。光源が画面外に
ある場合も、従来の GPU ごとの微分結果を維持するため Pixel Shader を使用します。
このため、Compute 化による高速化は保証されません。
画面外の光源による効果は画面内の情報に限られ、Forward レンダラーや透明物体による遮蔽には
対応しません。Unreal Engine の実装や画質・性能との一致を保証するものではありません。

## パーティクルエフェクト

GameObject に **Particle Effect** コンポーネントを追加し、Inspector の **Play** で再生します。
**Play On Awake** を有効にすると開始時に再生します。**Stop Emission** は新しい粒子の発生だけを止め、
既存粒子は寿命まで残ります。**Clear** は発生と既存粒子の両方を停止・消去します。
**Clear On Stop** を有効にすると停止時に粒子と Trail を即時消去します。
単一エミッターの **Simulation Speed** は時間倍率です。プレビューでは Preview Speed と掛け合わせます。

共有アセットの **Composite emitter editor** では、平行に配置するエミッターを追加・削除し、
ノード位置と開始／終了時刻を編集できます。選択したトラックの設定は下の Inspector で編集し、
アセットの保存操作で永続化します。トラックをすべて削除すると従来の単一エミッターに戻ります。
複合エフェクトは GPU で並列再生し、終了時刻では発生だけを停止して既存粒子と Trail は寿命まで残します。
複合タイムラインは各トラックの Simulation Speed に依存しないエフェクト秒で、各トラックの粒子時間には
それぞれの倍率を適用します。複合プレビューのシークは記録済み Transform から全トラックを再計算します。
複合エフェクトでは Prewarm とメッシュ発生は未対応で、いずれかのトラックに指定されている場合は
全体の再生を拒否します。全トラックの最大粒子数の合計が
シーン全体の GPU 枠上限を超える場合も拒否します。既存の単一エミッターにはこの制限はありません。
複合トラックの提出またはパーティクル描画パスが失敗した場合、全トラックを破棄してプレビュー／再生を停止します。

編集モードでは GameObject を一つ選択し、Inspector の **Preview Play** でゲーム全体を開始せずに
現在のシーン内で再生できます。**Preview Pause／Resume／Step／Stop** と **Preview Speed** で操作します。
選択を外すと描画と更新が止まり、再選択すると続きから再開します。無効な GameObject／Component は表示しません。
プレビュー再生中はシミュレーション時刻ごとの Emitter の Transform を記録します。**Seek (seconds)** は
現在のプレビュー記録範囲内（最大60秒）だけ指定でき、記録した移動を使って Seed から GPU 上で再計算して停止します。
範囲外や記録がない状態でのシークはエラーになります。負荷を抑えるため再計算は複数フレームに分け、
処理中は **Seeking...** と表示します。Distance Per Particle と Inherit Emitter Velocity は記録した移動に基づいて再現します。
Prewarm は開始時の Transform で再実行し、表示されるプレビュー時刻とシーク範囲には含めません。
設定を変更すると移動履歴は無効になるため、シークには Preview Play から記録し直す必要があります。
Pause 中や選択解除中の停止時間は記録せず、Step はその時点の Transform で進む1ステップとして記録します。
記録するのは GameObject の Transform であり、Animator の姿勢やスキニング済み発生メッシュの履歴は復元しません。
通常再生・プレビュー・事前再生・シークはいずれも GPU で実行します。
GPU プレビューでは、1 フレームのエミッター移動を固定ステップに分割して距離発生を処理します。
プレビューの粒子は保存されず、シーク中以外は Inspector の設定を通常どおり編集できます。
Game View には選択した発生形状と方向・Spread をギズモ表示します。

Color Over Lifetime のグラデーションでは点をドラッグして時刻と Alpha を変え、右クリックで色を編集できます。
Size／Speed Over Lifetime はグラフの点をドラッグでき、従来の数値入力も使用できます。
Inspector には全パーティクル描画の GPU 時間と描画提出数を表示します。直近の完了済みフレームの
合計で、選択中のエフェクトだけの時間ではありません。粒子・Trail の生存数や破棄数は読み戻しません。
テクスチャの読み込み失敗や描画提出の失敗なども Inspector に表示します。

Play 中の **Discard Runtime Settings** は選択した Component の設定を編集側から戻します。
**Apply Settings to Editor** は現在の設定を編集側に反映し、共有アセットから独立した Inline 設定にします。
共有アセット自体は変更せず、Scene への保存も自動では行いません。Play 中に新規作成したオブジェクトなど、
対応する編集側の Component がない場合は反映できません。

粒子の生成・更新・寿命切れ判定は
Compute Shader で行い、状態を GPU バッファに保持して Billboard を描画します。粒子状態の CPU 読み戻しは
行いません。固定レートと発生率カーブの積算、小数分の蓄積、Burst の発生数と確率抽選、
開始遅延による発生の抑制、循環スロットの選択は GPU で行います。
CPU は再生状態、時間区間とループ境界、乱数 seed を準備します。遅延を越えた更新では残り時間だけ連続発生に使います。
距離発生では CPU がエミッターの移動区間を取得し、GPU がワールド距離の端数を保持して、区間上の指定間隔に粒子を生成します。
速度継承は、エミッターの移動速度をシミュレーション空間に変換し、GPU で生成時の粒子速度に加えます。
時間発生と距離発生を併用した場合は、時間発生を先に割り当てます。
Burst は開始時、指定時刻、反復間隔、発生確率、発生数の範囲に対応します。粒子の生成は更新の末尾でまとめて行います。
1 更新での発生数は最大粒子数に制限し、
超過分は捨てます。スロットは従来どおり循環し、生存粒子を上書きする場合があります。
GPU の発生数や破棄数は CPU に読み戻しません。
描画フレーム内に同じ GPU エミッターへ複数の更新が提出された場合は、各更新の設定と Clear を保持し、
提出順に Compute Shader を実行して最後の状態を一度描画します。削除は未実行の更新を取り消し、
同じ ID を再提出した場合は状態を初期化します。未処理更新は全エミッター合計 4096 件まで、
粒子枠は各エミッターの未処理更新中の最大値を合計して 131072 枠までです。
上限を超える提出はエラーを記録し、既存の更新を変更せず失敗を返します。
`isAlive()` は GPU の生存数を読み戻さないため、発生し得た粒子の最大寿命を使って保守的に判定します。
GPU は更新後に生存スロットを一覧化します。全 GPU エミッターの
生存粒子と Trail／Ribbon／Beam／Lightning を同じ奥行き順に GPU で並べ、
間接描画で奥から合成します。生存数と描画順の CPU 読み戻しはありません。GPU エミッターの提出がないフレームは、
従来どおり CPU が描画順を決めます。Inspector の描画提出数には空の間接描画も含まれます。
通常／GPU／ソート粒子の描画リソースは共有Resource Heapのindexから参照し、ソート済みマテリアル配列もDescriptor Tableを使いません。
更新時間がゼロで初期化・Clear・距離のリセットなどが不要な場合は、GPU の発生・粒子更新・Trail 更新を省きます。
生存一覧も前回の結果を再利用し、非表示中に状態が更新された場合は再表示時に作り直します。
描画準備、寿命カーブなどの入力の CPU 側準備・転送、透明ソートは引き続き行います。

GPU シミュレーションは通常の Play と Editor Preview で利用できます。Tier 2 以上では、Billboard の全描画方向（速度による伸長を含む）、
全合成モード、深度による境界のフェード、屈折、補助テクスチャ、UV スクロール、拡張 Flipbook に対応します。
寿命カーブは、色・サイズ・幅・高さ・速度・角速度・追加加速度・追加速度・重力・抵抗の全 10 系統を GPU で評価します。
基本セットと最大 3 個の追加セットから生成時に 1 個を選び、線形／Smoothstep で補間します。
Play 中にカーブを編集しても、既存粒子は生成時のセットを使い続け、新規粒子だけが変更後の設定を使います。
GPU の実発生数を読み戻さないため、変更前のカーブは粒子が参照し得る最大寿命まで保守的に保持します。
短時間に多数回編集すると、実際に粒子が発生しなかった設定も一時的にメモリを消費します。
Trail を有効にすると、GPU はワールド座標の履歴を粒子の状態とは別のバッファに保持します。粒子の消滅後も残り、
各点は採取時のカーブ評価色を保持します。サンプルの寿命に応じて幅と透明度が減衰し、各区間は他の粒子と同じ奥行き順に描画します。
エミッターごとの Trail 枠は最大粒子数と同数、1 本につき履歴 32 点（現在位置は別枠）です。すべての枠を使っている間は、
新しい粒子は Trail なしで生成され、既存の履歴を上書きしません。
GPU シミュレーションやソートが利用できない場合は CPU へ切り替えず、再生を失敗させてログに記録します。
再生中の GPU 提出失敗時は該当エミッターを停止・破棄し、再生のやり直しが必要です。
CPU 粒子シミュレーションと粒子・Trail スナップショットの描画経路はありません。
GPU シミュレーションは Local Space と World Space に対応します。World Space の粒子は生成時の位置と方向を
ワールド座標に変換し、生成後のエミッター移動・回転・スケール変更には追従しません。
GPU の World Space 発生には逆行列を持ち、極端に縮小されていないエミッター Transform が必要です。無効な Transform ではエラーを記録し、
その更新の提出を拒否します。
Burst／連続発生、球・箱・円盤の発生形状、方向と Spread、速度、Lifetime、Gravity、Drag、
色／サイズ補間、Local／World Space を設定できます。Deferred では HDR ライティング後かつトーンマッピング前、
Forward ではシーン描画中に
深度テスト付き・深度書き込みなしで描画します。粒子同士はカメラ奥からソートしますが、透明モデルと
粒子間の相互ソートは行わず、粒子は透明モデルの後に描画します。
Ribbon／Beam／Lightning のカメラ向きと接合部も頂点シェーダーで計算します。
独立した Ribbon／Beam／Lightning の入力準備と、GPU エミッターがない場合の透明描画順の決定は CPU が担当します。

粒子数はコンポーネントごとに最大8,192、シーン全体で最大131,072です。プレビューと事前再生は
最大1/60秒の刻みで進み、通常再生の1フレームのシミュレーション時間は最大0.25秒に制限されます。コンポーネント設定は
Scene／Prefab に保存されますが、再生中の粒子状態は保存されません。
衝突、Sub-Emitter は含まれません。Mesh 粒子は GPU instancing で描画されます。

**Select Texture...** で画像を指定し、**Clear Texture** で従来の円形粒子に戻せます。テクスチャは
sRGB の RGB と直線の Alpha として読み込み、粒子色に乗算します。**Blend** は通常の **Alpha**、
加算の **Additive**、描画時に RGB へ Alpha を乗算する **Premultiplied Alpha**、
Alpha で効果を調整する **Multiply**／**Screen** を選べます。テクスチャは非乗算の色として指定します。
**Flipbook Columns／Rows** は画像を
均等な格子に分割し、左上から右へ、続いて下の行へ並べます。**Flipbook Playback** は寿命に沿う一度再生、
FPS指定、カスタムフレーム時間から選びます。FPS／カスタムは **Loop Count** で再生回数を指定し、
0 は粒子が生存する間ループします。**Random Flipbook Start** は粒子ごとの開始位置をEmitter Seedで再現可能にし、
**Blend Flipbook Frames** は隣接セルを時間比で混合します。Custom Timings では各セル番号と秒単位の時間を指定します。
画像は格子数で
割り切れるサイズを推奨します。隣接セルの混色を抑えるためミップは使わず、セル内側をサンプリングします。
テクスチャのパスは設定に保存されます。読み込み失敗時はログに出力して該当粒子を描画せず、再試行します。
描画設定は Scene／Prefab のパーティクル payload v17 とエフェクトアセットに保存されます。
従来の CPU／GPU 設定値はどちらも GPU 再生に移行し、新しい保存データは GPU を記録します。
payload v16 とエフェクトアセット v15／v16 も読み込めます。

**Orientation** はカメラ向き、速度方向、ワールド軸固定、水平面、指定したワールド方向への面、
速度方向に伸ばす **Stretched** を選べます。速度方向はカメラ面へ投影し、静止時や視線と平行な場合は
カメラ向きに戻ります。**Stretch By Speed** はワールド速度に応じた縦倍率の増分です。
Trail の向きは従来どおりカメラ向きです。

**Mesh Model** で静的な `.model`／`.mdl` を選ぶと Billboard の代わりにメッシュを描画します。
元モデルのノード変換と UV を使用し、マテリアルやライティングではなく粒子の色・テクスチャ・合成設定を
適用します。UV は 0～1 に制限し、スキニングされた頂点やモデルのアニメーション、影には対応しません。
Mesh 粒子は、粒子の生成・更新と描画用の姿勢計算を GPU で行い、
生存粒子ごとの間接描画を透明度の奥行き順に実行します。モデルの読み込みと GPU バッファの準備は CPU が担当します。
粒子と Trail を合わせた
描画頂点数は最大 1,048,576 で、超過時はログにエラーを出して描画を中止します。

**Soft Particle Distance** を正の値にすると、不透明物体の深度との距離に応じて粒子をフェードします。
距離はワールド単位で、0 の場合は従来の境界になります。透明物体と Trail は対象外です。
**UV Scroll** は粒子の経過時間に応じて各 Flipbook セル内の UV を繰り返し移動します。
値はシミュレーション秒あたりのセル数です。単一ピクセル幅のセルはその方向にスクロールしません。
**Secondary Texture** は粒子色に乗算し、**Mask Texture** の R は不透明度に乗算します。
**Distortion Texture** の RG を中心 0.5 のオフセットとして **UV Distortion** で拡大し、
粒子テクスチャの UV を歪めます。追加色は sRGB、マスクと歪みは Linear として読み込みます。
いずれかの指定画像を読み込めない場合は該当粒子を描画せず、ログと Inspector に表示します。
**Refraction (pixels)** は歪みマップの RG（未指定時は粒子の中心からの方向）を使って背景の参照位置を
画面ピクセル単位でずらします。粒子描画前のシーン画像を一度コピーし、すべての屈折粒子で共有するため、
透明モデルは含みますが他の粒子は屈折しません。粒子色で背景を乗算し、Alpha と通常の Blend 設定で合成します。
屈折が有効なフレームのみ画面全体のコピーを行います。画面外・現在のビューポート外は参照しません。

**Emission Shape** は球体内部、Box の内部、XZ 平面の円盤内部、円錐内部から均一に発生します。
円錐はローカル原点を頂点として +Y 方向に伸び、Shape Radius は底面の半径、Cone Height は高さです。
Box の値は中心から各面までの距離、Sphere／Disk の値は半径です。発生方向は形状とは独立して
**Direction／Spread Angle** で指定します。**Burst Count** は従来どおり再生開始時に一度発生します。
**Mesh Surface／Mesh Vertex** は **Emission Model** に指定した `.model`／`.mdl` の表面／頂点から
発生します。このモデルは粒子の描画形状に使う **Mesh Model** とは独立しています。
**Skinned Surface／Skinned Vertex** は同じ GameObject の有効な Model Renderer と Animator を使用し、
各更新で現在のスキニング姿勢を GPU に渡します。表面は姿勢およびワールド変換後の三角形面積に比例し、
各三角形内でも均一に選択します。頂点はモデルの各メッシュ頂点から等確率で選択します。
モデルや姿勢が無効な場合はエラーを出し、CPU へのフォールバックは行いません。
**Scheduled Bursts** は最大32個を追加でき、各時刻は Duration 内の秒数です。Looping が有効で
Duration が正の場合、指定した Burst は周期ごとに繰り返され、時刻0は再生開始時と各周期開始時に
発生します。Duration が0の場合、ループは区切られず、時刻0の Burst は開始時のみ発生します。
各 Scheduled Burst は発生確率、個数のランダム範囲、周期内の繰り返し回数と間隔を設定できます。
確率は粒子単位ではなく Burst の各発生ごとに判定します。極端に短い周期でランダム判定の回数が
シミュレーション刻み当たり8192を超える設定は拒否されます。
停止時は以後の Burst を発生させません。発生はシミュレーション刻み単位で処理され、粒子上限を超えた
分は破棄されます。

**Start Delay** は再生開始から発生までのシミュレーション秒数です。**Prewarm** は正の Duration を持つ
ループに使用でき、開始時の Transform を固定して1周期を事前計算します。負荷を抑えるため1フレームに
最大16ステップを計算し、完了までは描画せず通常の時間を進めません。完了後に Start Delay が始まります。
事前再生は Simulation Speed の影響を受けず、Start Delay 中は生成済み粒子も停止し、描画されません。
事前計算中に設定が外部から変更された場合は中断され、再生し直す必要があります。

**Color／Size／Speed Over Lifetime** では、0～1の粒子寿命に対し最大32個のキーを設定します。
既定ではキー間を線形補間し、**Smooth Lifetime Curves** では滑らかな smoothstep 補間に切り替えます。
キー範囲の外では端の値を使用します。色とサイズのキーは Start／End の補間を
置き換え、キーがない場合は従来の補間に戻ります。速度キーは移動速度への倍率で、キーがなければ1です。
倍率は重力と Drag を含む速度による移動量に作用し、速度そのものを消去しないため、0から再び増加できます。

**Random Initial Size and Color** を有効にするとサイズと RGBA の各成分を指定範囲から粒子ごとに抽選します。
Color／Size Over Lifetime のキーを指定すると、それぞれのキーが初期値を含む補間を置き換えます。
**Initial Width / Height Scale** で共通サイズに対する横・縦の倍率を指定し、
**Width／Height Over Lifetime** で各軸の倍率を個別に変化させます。
**Initial Rotation** と **Angular Velocity** はラジアンとラジアン毎秒の範囲で指定します。
**Angular Speed Over Lifetime** のキーは角速度への倍率で、負の値によって回転方向も反転できます。
空の場合は倍率1です。乱数は Seed から再現され、既存データの初期設定は従来どおりです。
**Acceleration／Velocity Over Lifetime** はシミュレーション空間での加速度・追加速度です。
**Gravity／Drag Multiplier Over Lifetime** は既存の重力・抵抗に対する倍率で、省略時は1です。
**Curve Set** は基本セットに加えて最大3セットを追加でき、粒子の発生時にいずれか1セットが
等確率で選択されます。各粒子は発生時のカーブを保持します。

**Distance Per Particle** はエミッターのワールド移動距離ごとに粒子を発生します。0で無効です。
移動中の発生位置は前回位置と今回位置の間で補間され、粒子数上限を超えた分は破棄されます。
**Inherit Emitter Velocity** は発生時のエミッターのワールド速度を粒子速度へ加える倍率です。
最初の計測、Pause 復帰、プレビューの選択復帰では移動速度を0として扱います。
Local Space では現在の Transform の逆行列で速度と発生位置を変換するため、逆行列を作れない場合は
そのフレームの移動連動発生を行わずログにエラーを出力します。Preview のシークでは記録した Transform の移動を再生します。
Prewarm は開始時の Transform を使い、Emitter の Animator／スキニング姿勢履歴は記録しません。
キー設定は粒子の発生時に確定し、編集中の変更はそれ以降に発生する粒子に反映されます。

**Trail** を有効にすると、その後に発生する粒子の移動軌跡をカメラ向きの帯として描画します。
**Trail Lifetime** は軌跡の各点が消えるまでの秒数、**Trail Width** と **Trail Min Distance** は
ワールド単位の帯幅と記録間隔です。色は各点の発生時の粒子色を引き継ぎ、古い点ほど透明かつ細くなります。
合成は粒子発生時の Blend に従います。**Trail Texture** は帯全体に1枚を伸ばし、
**Trail UV Scroll** は再生時間に対する毎秒のスクロール量です。Flipbook は使用しません。
スクロールの時刻は Simulation Speed を適用したシミュレーション秒で、Start Delay 中も進みますが
Prewarm の時間は含みません。Pause 中は停止し、Preview の Step や記録済み範囲の Seek では
粒子と同じ時刻に合わせて再現します。複合エフェクトでは各トラックの Simulation Speed を使います。
**Trail Width Along Length** と **Trail Color Along Length** は、古い端を0、新しい端を1とした
ワールド空間の帯の長さに沿う倍率です。カーブは最大32キーの線形補間で、空の場合は倍率1です。
幅と色の倍率は既存の幅・粒子色・フェードに重ねて適用します。テクスチャ、スクロール速度、
カーブの変更はそれ以降に発生する Trail に適用されます。
軌跡は Local Space の粒子もワールド空間に残り、粒子消滅後も各点の寿命までフェードします。
Stop Emission は残った粒子と軌跡を消さず、Clear／Play の再開始は両方を消去します。Pause 中は軌跡も停止します。
ゲーム全体を Pause した場合も、粒子と Trail は停止直前の状態で表示されます。
設定変更は新しい粒子から反映されます。1本あたりの記録点は最大32個、同時に保持する軌跡は
コンポーネントの Max Particles までです。フェード中の軌跡もこの枠を使い、空きがない場合は
新しい粒子の Trail を生成せず警告します。Trail の最大区間数は各エミッターの最大粒子数と履歴点数の積です。
粒子と Trail はそれぞれの中心の奥行きで並べますが、透明モデルとの相互ソートは行いません。

**Particle Ribbon** は粒子に依存しない独立したカメラ向きの帯です。Inspector の **Ribbon** は編集点列、
**Beam** は先頭と末尾を結ぶ2点の帯、**Lightning** はSeedに基づく点列を更新間隔ごとに生成します。
制御点ごとに位置・色・幅を指定でき、合成モードも設定できます。Local Space の編集点はGameObject変換を受け、
**setWorldPoints**／**setWorldEndpoints** の実行時APIで渡した点は常にワールド座標です。実行時点はScene／Prefabに保存されず、
**clearRuntimePoints** で編集用の点列へ戻せます。Ribbon payload v2 に設定を保存し、GPU描画上限はScene全体で
4,096本、65,536点です。Ribbon payload v1 も読み込めます。透明モデルとの相互ソートは行いません。
**Texture** は帯全体に1枚を伸ばし、**UV Scroll** は再生中の毎秒のスクロール量です。
**Width Along Length** と **Color Along Length** は先頭を0、末尾を1としたワールド空間の長さに沿う倍率で、
制御点の幅・色と乗算されます。各カーブは最大32キーの線形補間で、空の場合は倍率1です。
Ribbon／Beam／Lightning の設定変更は現在の帯に反映されます。UVスクロールは再生開始時にリセットされ、
Pause 中は停止します。エディターの非再生中はスクロールしません。幅キーによる区間分割後の頂点数が
描画上限を超えた場合はエラーになります。
独立した Ribbon／Beam／Lightning は Particle Effect の Preview Seek とは連動しません。

**Emission Rate Over Emitter Cycle** のキーはEmitter周期の正規化時刻に対する絶対発生率（個／秒）です。
キー間は線形補間し、各シミュレーション区間でカーブを積分して発生数を求めるため、フレーム刻みに依存しにくく、
Loop境界を跨ぐ発生率も積分します。キーが空の場合は従来の固定 **Emission Rate** を使います。

**New Asset** で現在の設定から共有アセットを作り、**Save Asset As...** で `.particleeffect` に保存します。
**Open Asset...** で読み込むか **Effect Asset** から登録済みアセットを選択すると、複数コンポーネントで
設定を共有できます。編集は共有先に反映されますが、ファイルへの保存は **Save Asset** で明示的に行います。
**Reload Asset** は未保存の編集を破棄します。**Make Unique** は現在の設定から新しい GUID の
未保存アセットを作成します。保存済みアセットを別のファイルにする場合は、参照先の整合性を保つため
**Make Unique** で新規アセットを作ってから **Save Asset As...** で保存します。
**Inline** を選択すると現在の設定を payload に保持してアセット参照を解除します。payload v16／v17 は
Inline 設定をサポートしますが、これより古い payload version は読み込めません。

Scene／Prefab はアセットの GUID と正規化した絶対パスを保存するため、参照先アセットを先に保存してください。
移動・削除、GUID 不一致、不正データは読み込みエラーになります。Play 開始時には未保存アセットも複製先から参照でき、Play 中の Inspector 編集は
そのランタイムコンポーネントだけの一時設定になり、Stop 時に破棄されます。

プロジェクトのルートから起動します。

```powershell
.\x64\Debug\GameEngine.exe
.\x64\Debug\GameEngine.exe --runtime --scene ".\Assets\Scenes\My Game.scene"
.\x64\Debug\GameEngine.exe --help
```

## デバッグプリミティブの視錐台カリング

FSR 3 有効時は出力と深度の解像度が異なるため、デバッグプリミティブを深度テストなしで重ねて描画します。
FSR 3 無効時は従来どおり深度テストを使用します。

デバッグプリミティブは、描画時のカメラ行列から作った視錐台で線分と各形状の境界を判定し、
完全に視界外の要求を頂点展開前に除外します。視錐台と交差するものは描画を維持します。
球・箱・円柱・カプセルは共通の形状頂点を再利用し、行列、寸法、色をインスタンスごとに転送します。
任意線分とグリッドは従来どおり線分頂点として描画します。物理デバッグの線分要求は一括提出します。
物理メッシュと凸メッシュは、同じフレームの Camera snapshot にジッターが加わらない場合、
形状全体の境界が視界外なら線分生成を省略します。Temporal AA が有効な Camera では、
ジッターによる表示欠落を防ぐため事前判定を行わず、描画側の視錐台判定を使用します。

## PostEffect Phase 1 の実行仕様

`DX12Renderer::setPostProcessPasses` は、フレーム間にレンダースレッド上で
`PostProcessPassDescription` snapshot の順序付きリストをコピーします。
各定義は不変のコンパイル済みピクセルシェーダー snapshot と16個の float パラメーターを所有します。
設定が無効な場合はログを記録して false を返し、現在のリストを置き換えません。
置き換えが成功すると、最後の GPU 使用完了を待って不要になった一時ターゲットを解放します。 共有シェーダーは snapshot の存続中に変更されません。バイトコードを置き換える場合は、
新しい snapshot／リストを送信してください。

現在の Deferred カラーパスは次のとおりです。

```text
G-Buffer -> HDR ライティング -> 透明ジオメトリ
         -> トーンマッピング前のカラー処理
         -> Bloom -> OCIO (トーンマッピング前を選択した場合)
         -> 手動／自動露出 + ACES 2 SDR 出力変換 (線形 HDR -> 線形 LDR)
         -> トーンマッピング後のカラー処理
         -> OCIO (トーンマッピング後を選択した場合) -> ビネット -> 色収差 -> FXAA -> フィルムグレイン
         -> sRGB エンコード -> デバッググリッド／Runtime UI／エディター UI -> 表示
```

どちらの段階も、定義がリスト内のどこにあったかにかかわらず、段階内の登録順を維持します。
任意ターゲットはすべて linear RGBA16F です。`resolutionDivisor` (1-16) は、全ターゲット寸法を
切り上げ除算して使います。縮小時のカメラ境界は一時テクセル全体を覆い、サンプリング範囲は
ソースの viewport 内に制限されます。フルサイズのパスでは元のカメラ境界を厳密に維持します。
ターゲットが同時に入力と出力として使われることはありません。
返却されたテクスチャは同じコマンドリスト内で後から再利用できますが、フレームをまたぐ再利用と
破棄は、対応する scene-submission fence の完了を待ちます。Forward、カメラの clear mode が
`Nothing` の場合、G-Buffer デバッグビューではリストを迂回します。

有効な LDR パスや組み込み LDR エフェクトがない場合、トーンマッピングと sRGB エンコードは
最終出力パスに統合されます。そのため、空またはすべて無効なリストではスクラッチテクスチャを
追加しません。露出は1回だけ適用されます。
LDR エフェクトが有効な場合、トーンマッピング後の中間画像は sRGB ではなく linear half-float です。
表示時のアルファは 1 です。`captureFrame` は任意エフェクト適用**前**のシーン HDR を保持し、
UI 描画後に最終表示をキャプチャします。Forward のキャプチャには HDR 画像がありません。

ピクセルシェーダーは `Assets/Shaders/PostProcess.hlsli` をインクルードし、
`PostProcessVertex` を使って `loadInputColor(input.position.xy)` を呼び出します。
標準の b0 には viewport、露出／変換フラグ、入力・副入力・第3入力と sampler の共有Heap index があり、
b1 は最大11個の `float4`、b2 は副入力 viewport です。グラフィックス Root Signature に
t0/t1/t2 の Descriptor Table はありません。標準helperは `loadInputColor`、`sampleInputOffset`、
`sampleSecondaryViewport` などから共有Resource Heapを直接参照します。
従来の t0/t1/t2 リソース宣言を直接使うカスタムシェーダーは、標準helperまたは直接index参照へ更新してください。
フル解像度で viewport が同じ場合は、正確なコピーを維持するため整数テクスチャ読み込みを使います。
`ColorOutput.hlsli` は sRGB 変換を共有します。必須出力パスはb0のdescriptor indexからACES 2の内部LUTを共有Resource Heapより直接参照し、
`s1` のpoint clampを共有Sampler Heapから参照します。
G-Buffer の Emission デバッグ表示は出力変換を通さず、線形値を 0–1 に制限して表示します。

### OCIO GPU パスの低レベル登録

`DX12Renderer::setPostProcessOcio` は、呼び出し側でコンパイルした OCIO ピクセル
シェーダーと、OCIO が生成した 1D／2D／3D LUT の値を登録します。`nullptr` で解除できます。
設定はフレーム間にレンダースレッドから行ってください。失敗時は既存設定を保持します。

シェーダーのラッパーは入力画像、OCIO LUT、samplerを共有Heapのdescriptor indexから参照し、
通常のPostEffectフレーム定数に `b0`、16 floatのパラメーターに `b1` を使用します。
OCIO LUTは最大38枚、値は有限のRまたはRGB float配列で、Xが最も速く変化する順序です。
各LUTの `resourceIndexSlot` は0..37で重複不可、`samplerIndexSlot` は0..37です。
同じsampler slotを共有するLUTは補間方法を一致させてください。ルートSRV
`t0, space1` が38個のResource Heap indexと38個のSampler Heap indexを保持します。
生成済みOCIOアセットはformat v2です。v1のアセットは再コンパイルしてください。
シェーダーは `b0` のソース／ターゲット viewport が異なる場合も正しくサンプリングする必要があります。

有効な Camera PostEffect の weight と登録時の contribution で変換結果をブレンドします。
LUT の初回転送は描画コマンドに記録され、再設定・解除・終了時には使用中の GPU 完了を
待って PSO、テクスチャおよび descriptor を解放します。Shader のリビルド時にも OCIO の
PSO を再構築します。
`PostProcessCameraSnapshot::ocio` に不変の設定を渡すと、その Camera の描画では共通登録より
Camera 固有の設定を優先します。Camera 間で設定が変わる場合は前回の GPU 完了を待って
固有リソースを置き換えます。スナップショットが空の場合は共通登録を使用します。

ビルド前に vcpkg の manifest モードで `x64-windows-static` の依存関係をインストールします。
MeshOptimizer と OpenColorIO はルートの `vcpkg.json` で管理します。

### MeshOptimizer（メッシュ最適化）

リポジトリのルートで `vcpkg install --triplet x64-windows-static` を実行して依存関係を復元します。
FBX のモデルインポートでは MeshOptimizer を使って完全一致する頂点を統合し、マテリアルごとの
頂点キャッシュ、Opaque マテリアルのオーバードロー、メッシュ全体の頂点フェッチ順の順に最適化します。
半透明および Opacity テクスチャ付きの描画範囲は、オーバードロー最適化の対象外です。既存のモデルアセットへ反映するには
FBX から再インポートしてください。保存済みの `.model` / `.mdl` には自動適用されません。
静的リンクのため追加 DLL は不要です。MIT ライセンス文書はビルド出力へコピーされます。
オーバードロー最適化は頂点キャッシュ効率の悪化を最大 5% まで許容します。効果は GPU とシーンに依存するため、
同じシーン・解像度・設定で **Performance Profiler** の GPU Frame 時間を比較してください。
静的メッシュには index 数がおよそ 1/2、1/4 の2段階の LOD も生成します。画面上の投影誤差が
1 ピクセル以下になる最も粗い LOD を選び、影は常に元のメッシュを描画します。スキニング対象と
半透明・Opacity テクスチャ付きマテリアルは簡略化しません。モデル形式は v5 へ更新し、v3/v4 形式の
保存済みモデルも引き続き読み込めます。頂点とインデックスはロスレスエンコードで保存し、元データより
小さくなる場合だけ圧縮形式を使います。読み込み時にデコードして既存のメッシュデータへ復元します。
既存のモデルは自動変換されないため、圧縮を反映するには FBX から再インポートしてください。

### OCIO アセットの生成と使用

OpenColorIO はルートの `vcpkg.json` で管理します。Editor の Camera または
Volume Profile の Post Effects で **OpenColorIO** を開き、入力・出力色空間と必要に応じて
Look、適用段階を指定して **Generate OCIO Asset** を押します。`.ocio` 設定ファイルを選び、
生成先の `.ocioasset` を保存してください。既存の成果物は **Open OCIO Asset** で選択できます。
設定選択画面では拡張子を限定しません。次の保存画面は生成先の `.ocioasset` 用です。
選択時にアセットと有効スイッチが override されます。Intensity と Camera／Volume の weight
は変換前後の画像をブレンドします。

トーンマッピング前は線形 HDR、後は sRGB エンコード前の線形 LDR を入力とします。
複数 Volume のアセット参照は優先順位順に最後の有効な override が選ばれ、異なる変換間を
補間するものではありません。Profile／Camera は保存済み成果物のパスを参照します。Runtime に
その `.ocioasset` が必要ですが、元の config、参照 LUT、DXC は不要です。config の変更後は
アセットを再生成してください。OCIO の動的 GPU uniform は静的アセットでは対応せず、
生成時にエラーになります。旧 Color Grading／LUT の設定は移行されません。

`Assets/Shaders/OCIO/NeutralGame.ocio` は SDR 向け Look のサンプルです。Source と
Destination に `Linear`、Look に `Neutral` または `Cinematic` を指定し、After Tone Mapping を
オフにして生成してください。`Neutral` は線形 HDR で彩度を少し抑え、無彩色は変えません。
`Cinematic` は影をわずかに青寄り、明るい部分を暖色寄りにし、コントラストを高めます。
トーンマッピングと sRGB エンコードはエンジン側で行うため、この設定には含まれません。
これらの Look 自体に LUT は不要です。別の config から LUT を参照する場合は、生成時に LUT も必要です。

同じ config の `SlayFilm` は写真向け LUT を使用します。Source／Destination を `Linear`、
Look を `SlayFilm` にして、**After Tone Mapping をオン**にして生成してください。LUT の
入出力は sRGB 相当と仮定し、Look 内で線形 LDR との変換を行います。元 LUT は入力色空間を
明示していないため、実際のシーンで仕上がりを確認してください。LUT は生成時に読み込まれ、
`.ocioasset` に内包されます。LUT の変更後は再生成が必要です。

LUT: [slay](https://www.slaycamera.com/) の
[slay Film](https://github.com/slaycamera/luts/blob/a1709044efe115640dde1dee17d4185fc059af0d/luts/slay-04-film.cube)。
原本を無変更で使用しています。ライセンスは
[CC BY 4.0](https://creativecommons.org/licenses/by/4.0/) です。

これは意図的に、フル機能のレンダーグラフではなく、色のみを扱う小規模なグラフィックスパス基盤です。
深度／法線入力、コンピュートパス、履歴、カスタムシェーダーアセット／ホットリロードの追跡は
後続フェーズで扱います。Profile の編集機能は以下の Phase 2 で別途実装されています。
共通出力シェーダーは既存の ShaderManager リロード処理に参加し、ユーザー提供の snapshot は
明示的に置き換えます。

## PostEffect Phase 2 Profile と Camera の編集

Inspector で **Camera** を選択して **Post Effects** を展開します。Post Effects の設定は
Profile と Camera のローカルオーバーライドで共有され、Deferred レンダリングで実行されます。
露出は Post Effects の **Exposure** で設定します。診断／カスタムパス API も利用できます。

- **Enable Post Effects** は、このカメラで Profile レンダリングを有効にします (既定では無効)。
  **Weight** は `[0,1]` の有限な寄与率です。Phase 3 では中立値から各パラメーターをブレンドします。
  FXAA と DoF は例外で、それぞれ元画像とフィルター後の画像をブレンドします。
- **New Profile**、**Open Profile...**、**Shared Profile** で共有アセットを作成／読み込み／選択します。
  **Edit Shared Profile** は公開済みの不変 snapshot を更新し、参照するすべてのカメラに影響します。
  **Make Unique** は元アセットを変更せず、新しい未保存 GUID を作成してこのカメラに割り当てます。
- **Save Profile** は既存ファイルへアトミックに書き込みます。**Save Profile As...** は
  `.postprofile` を書き込み、そのアセットの登録パスを更新します。**Reload
  (discard edits)** は、検証が成功した場合に限り、ディスク上の値で編集内容を明示的に置き換えます。
  Inspector は未保存の編集があることを表示します。
- 各パラメーター左側のチェックボックスは **override** を意味します。未チェックの値は定義値を
  保持しつつ、直前のレイヤーの値を継承します。エフェクトの Enabled スイッチもオーバーライド
  できるため、Profile で有効なエフェクトをカメラ側から明示的に無効にできます。
- **Camera Overrides** は共有アセットの編集ではなく、独立してシリアライズされる値です。
  **Reset Overrides** は中立の既定値に戻し、オーバーライドフラグを解除します。
  解決順序は engine defaults -> enabled Profile overrides -> enabled local parameter overrides です。
  Phase 4 ではこれら Camera レイヤーの前に Volume をブレンドします。

`PostProcessProfileManager` は世代確認付きハンドルを使い、不変の
`shared_ptr<const PostProcessProfile>` snapshot を所有します。Profile 更新で古い snapshot は
変更されません。CPU 専用の `RenderView::postProcess` には解決済みの値、カメラの有効状態と
weight が入り、マネージャーハンドルや GPU リソースは含まれません。後続の編集でキュー済み
render view が変化することはありません。固定露出は EV 段、contrast/saturation は百分率、
色は **linear RGB** で表します。スカラー／色の範囲は Inspector と設定検証で共通です。

Scene/Prefab の Camera payload v7 は、enable、weight、ローカル値／フラグ、Volume layer mask、
Profile GUID と UTF-8 でエンコードした正規化済み絶対パスを保存します。v7 以外の payload は
読み込めません。プロジェクトの起動に
新しい Profile アセットは不要です。GUID 不一致、古い参照、未対応バージョン、非有限／範囲外の値、
ファイルの切り詰めは黙認せず、診断情報を出します。同じ GUID の別パス登録はマネージャーが
拒否します。独立した ID を作るにはファイルをコピーせず **Make Unique** を使ってください。
エディター外でファイルを移動した場合は Profile の再割り当てが必要です。このフェーズでは
アセットデータベースや自動再配置は導入しません。

参照先 Scene/Prefab を保存する前に、新規 Profile を保存してください。Scene ファイルに保存されるのは
参照であり、共有アセットの編集内容ではありません。編集内容を永続化するには Profile を別途保存します。
初回 Profile 保存前でもメモリ内の Play 複製は動作します。不変アセットのみを共有し、ローカル
オーバーライドは独立して保持されます。既存エディターと同様、Play 中は Inspector 編集が無効です。

## PostEffect Phase 3 の組み込みエフェクト

Camera Weight が 0、カメラが無効、またはエフェクト設定が中立の場合は、描画1回・割り当て0回の
基本経路を維持します。LDR パスが不要な場合、露出と色調整は表示変換に統合されます。
DoF の解像度や Maximum Blur 変更時を除き、設定変更で GPU fence 待ちは発生しません。一時リソースは既存の
fence 対応プールで管理します。Forward、`Nothing` clear mode、G-Buffer デバッグビューでは
カメラエフェクトを迂回します。後処理後も UI とエディターグリッドを描画します。
アクティブ Camera を削除すると、その PostEffect snapshot はクリアされます。

- **Bloom** は川瀬式のマルチスケール方式です。初期パスはBT.709輝度でハードしきい値を適用し、
  13サンプルのKarisアンチファイアフライ重みで1/2縮小します。以後は各段で分離9タップGaussian
  ブラーをかけながら最大5段階まで切り上げ半分縮小し、正規化した2x2線形サンプルで低解像度側から
  順にアップサンプル・加算します。最後もtentフィルターで元画像へ加算します。しきい値は露出前の
  scene-referred BT.709輝度で評価し、`-1` は全ピクセルを含めます。Size Scale はGaussianの
  サンプル半径、Scatter は各低解像度レベルの加算寄与、Intensity は最終HDR加算の強度を制御します。
  各段階は Compute Shader で実行し、RGBA16F の typed UAV store に対応する GPU が必要です。
  一時画像は既存の fence 対応プールで管理し、描画回数とは別に dispatch 回数を記録します。
- **Exposure** の Mode は Off、Manual、Automatic から選びます。Manual は `exp2(EV * Weight)`、
  Automatic は測光結果から求めた EV を使います。Volume の補間中は両モードを連続的に切り替えます。
  設定値はモードとは別にオーバーライドできます。極端な EV でのオーバーフローを防ぐため、
  トーンマッピング入力は RGBA16F の有限最大値に制限されます。
- **ACES 2 SDR** は OpenColorIO 2.6.0 の公式組み込み CG config
  `cg-config-v4.0.0_aces-v2.0_ocio-v2.5` にある `Linear Rec.709 (sRGB)` から
  `sRGB - Display` の `ACES 2.0 - SDR 100 nits (Rec.709)` View への変換です。
  手動または時間適応型の露出は入力に一度だけ適用されます。最終出力は HDR10 ではなく
  8-bit SDR です。LDR エフェクトがある場合は View の表示値を sRGB デコードして線形 LDR に戻し、
  エフェクトの後に一度だけエンコードします。LDR エフェクトがない場合は View の表示値を直接出力します。
  内部 LUT はコンパイル済みシェーダーと共にエンジンへ組み込まれるため、Runtime での
  OCIO 設定ファイル、DXC、外部 LUT の読み込みは不要です。
  この出力変換の生成元は `Tools/Shaders/GenerateAcesOutput.cpp` です。OpenColorIO 2.6.0 の
  ライセンスは `Assets/Shaders/OCIO/OpenColorIO-LICENSE.txt` に記載し、ビルド先にもコピーします。
  このファイルは配布に必要なため、フォルダ整理時にも削除しないでください。
- **OpenColorIO** は生成済み変換を HDR または線形 LDR に適用します。

- **Vignette** はトーンマッピング後に linear RGB 色をブレンドします。Intensity はゼロから
  ブレンドし、smoothness は放射状減衰を制御します。roundness は viewport 正規化距離と
  アスペクト補正距離を混合します。
- **Chromatic Aberration** は Vignette 後に viewport 中心から放射状に赤／青チャンネルを
  分離します。Start Offset は効果開始半径を制御し、サンプリングはアクティブ Camera の
  viewport 内に制限されます。
- **FXAA** は知覚輝度で方向性エッジを検出し、端点検索範囲を制限します。エッジ再構成と
  サブピクセル再構成を組み合わせ、フィルター済み **linear LDR** 結果を Weight でブレンドします。
  浮動小数点演算の contraction 差があっても近いエッジを安定させるため、輝度比較には12ビットの
  小数精度を使用します。
  sRGB エンコードは最終段階のみです。
- **Film Grain** は FXAA 後の linear LDR に、フレームごとに変化する hash noise 粒子を加えます。
  Intensity は振幅を、Response は暗部へ適用する重みを制御します。
  Seed はエフェクトが有効なフレームでのみ進み、shader 定数を通じて正確に渡されます。

ACES 2 の生成済みシェーダーと LUT を再生成する場合は、依存関係を復元した後、
リポジトリルートの x64 Native Tools Command Prompt で次を実行します。

```bat
if not exist Build\Aces2 mkdir Build\Aces2
cl /nologo /std:c++20 /EHsc /MT /I"vcpkg_installed\x64-windows-static\include" /Fo"Build\Aces2\GenerateAcesOutput.obj" /Fe"Build\Aces2\GenerateAcesOutput.exe" "Tools\Shaders\GenerateAcesOutput.cpp" /link "vcpkg_installed\x64-windows-static\lib\*.lib" bcrypt.lib gdi32.lib user32.lib
Build\Aces2\GenerateAcesOutput.exe .
```

`Assets/Shaders/Aces2Output.hlsli` と `Source/Graphics/PostProcess/Aces2Luts.h` は同時に
生成されるため、片方だけ編集・更新しないでください。通常のビルドでは再生成は不要です。

すべての組み込みシェーダーは ShaderManager の依存関係／ホットリロード追跡に参加します。
再ビルドでは候補 PSO をすべて構築してから、既存パイプラインを置き換えます。
Bloom の複数入力パスで出力をいずれかのソースとエイリアスさせることはありません。
サンプリングは Direct3D の暗黙の viewport scissor (右端／下端を floor) に従うため、
小数 viewport でも一時ターゲットの未描画領域である右端／下端の行をサンプリングしません。

## PostEffect Phase 4 の Volume

GameObject に **PostProcessVolume** コンポーネントを追加し、Inspector で共有
`.postprofile` を割り当てるか作成します。Camera と同じ Profile の open/edit/save/reload/
Make Unique 操作を使えます。physics collider や physics update は不要です。
1つのオブジェクトに追加できる Volume コンポーネントは1つです。Camera の
**Enable Post Effects** が全体の有効／無効を制御し、**Volume Layer Mask** は Volume
GameObject Layer に対する独立した16進数32ビットマスクです。マスク `00000000` は Camera
Profile/Overrides を無効にせず Volume のみを除外します。

エンジンが描画する Scene と同様に、アクティブ Scene と persistent Scene のみが対象です。
無効なコンポーネント、非アクティブな階層、破棄待ちのオブジェクト／祖先は除外されます。
Profile が未割り当ての場合は寄与しません。古い Profile ハンドルは一度だけ診断を出して
スキップし、削除や Play 中の Scene 切り替え後にコンポーネント登録が残ることはありません。

### 形状と適用順

- **Global** はどこでも Weight を適用し、Transform は無視します。
- **Box** はローカル中心と正のローカル全サイズを使います。階層、回転、非一様／反転スケールを
  含むエンジンのワールド TRS に従います。減衰には角を含む向き付き Box までの
  ワールド空間距離を使います。
- **Sphere** はローカル中心と正のローカル半径を使います。ワールド半径はローカル半径に
  ワールドスケール軸の絶対値の最大値を乗じた値です。
- **Blend Distance** は形状の**外側**に設けるワールド単位の境界帯です。形状の内側／境界上では
  Volume Weight 全体が影響します。外側では
  `Weight * smoothstep(0,1,1-distance/BlendDistance)` により滑らかにゼロへ減衰します。
  Distance が 0 の場合は意図的に明確な境界になります。無効／退化したローカルワールド変換は
  診断を出して、復旧するまでスキップします。

小さい **Priority** から適用します。同じ優先度は persistent GameObject GUID 順、
Scene をまたぐ場合は Scene GUID 順で決まります。列挙順やメモリアドレスには依存しません。
適用順は次のとおりです。

```text
neutral defaults -> spatial Volumes (Priority/GUID)
                 -> Camera Profile overrides -> Camera local overrides
                 -> global Camera Weight -> built-in GPU effects
```

オーバーライドのチェックが有効なパラメーターのみが対象です。数値／色の値は Volume の影響度で
補間され、Enabled スイッチは 0 から 1 までの別個の連続寄与率で補間されます。
未チェックのスイッチは直前の寄与率を保持します。優先度の高いレイヤーで明示的に無効にすると、
直前のエフェクトは突然置き換わらずにフェードアウトします。

数値と Enabled の補間は**独立**しており、その後に Camera Weight を一度だけ適用します。
たとえば中立設定から、Enabled=true、EV=4 の露出 Profile を Volume の影響度 0.5 で適用すると、
EV=2、Enabled の寄与率は 0.5 になります。さらに Camera Weight=1 を適用した露出は EV=1 です。
Enabled が寄与率 1 で継承されている場合は、数値だけが補間されます。Bloom/Vignette の強度、
露出 EV、色調整にはそれぞれ連続した寄与率を使い、FXAA は未処理画像とフィルター済み画像を
ブレンドします。時間履歴やカメラ依存の GPU 設定を追加せず、Boolean の境界で生じる急な変化を
避けます。

### 永続化と検証

Volume payload v1 は形状情報、priority、weight、保存済み Profile GUID／UTF-8 パスを保存します。
Camera payload v7 は Volume mask を含む現行設定を保存し、v7 以外は読み込みません。
Scene/Prefab の保存前に参照先 Profile を保存してください。共有 Profile の編集内容が暗黙に
保存されることはありません。無効な payload、GUID／パス不一致、保存失敗の場合は以前の
設定／出力を維持します。メモリ内の Play 複製では未保存 Profile を使え、不変アセットを共有しつつ
Camera と Volume の設定は独立して複製されます。既存 Scene に新しいアセットは不要です。

各 Camera は CPU 専用の収集用ワークスペースを再利用します。コンポーネント／アセットへの
ポインターが RenderView に渡ることはなく、後続の Profile／Transform 編集でキュー済み snapshot
が変更されることもありません。無効または weight がゼロの Camera は Volume の収集を省略します。
割り当て失敗は明示的に診断され、そのフレームの Camera エフェクトを無効にします。
Volume の変更で PSO を再構築したり GPU 待ちを強制したりすることはありません。

## PostEffect Phase 5 のカスタム HLSL Effect アセット

Camera または Volume の共有 Profile Inspector から **Custom Effect** を作成します。
HLSL ソースファイルを選び、エントリーポイントと linear color stage を設定して
**Apply & Compile** を実行します。保存した `.posteffect` にはアセット GUID、ソースパス、
エントリーポイント、stage、resolution divisor、パラメーターメタデータが格納されます。
Profile はこれらのアセットへの順序付き参照と、有効状態、パラメーター値を保存します。
参照する Profile を保存する前に Effect アセットを保存してください。現行 Profile version 6 のみを読み込みます。

Custom Effect は既存のフルスクリーン Root Signature と
`Assets/Shaders/PostProcess.hlsli` のdirect-indexing契約を使います。独自の root signature、
register-bound resource、samplerは宣言しません。Pixel Shader は `PostProcessVertex` を受け取り、
`float4 : SV_Target0` を返し、`loadInputColor` で入力をサンプリングします。
また `parameters[0..3]` から最大16個のスカラー定数を読み取ります。Inspector には、
アセットで宣言されたパラメーターのみが設定範囲とともに表示されます。ソースでは
`PostProcess.hlsli` をインクルードし、旧t0/t1/t2/s0 resource declarationsを直接参照する
シェーダーは移行してください。b0/b1/b2の定数レイアウトは既存helperに合わせます。

```hlsl
#include "PostProcess.hlsli"

float4 psTint(PostProcessVertex input) : SV_Target0
{
    const float4 source = loadInputColor(input.position.xy);
    return float4(source.rgb * parameters[0].x + parameters[0].yzw, source.a);
}
```

対応するプロジェクトサンプルは `Assets/Shaders/PostProcessExample.hlsl` です。
入力色の領域はアセットの stage に従います。**Before Tone Mapping** は線形 HDR、
**After Tone Mapping** は最終 sRGB エンコード前の線形 LDR です。
解像度の除数は 1-16 に制限されます。カスタムシェーダーの出力は Volume の影響度と
Camera Weight を合成した値で直前の画像にブレンドされるため、形状境界が連続し、
入力アルファも保持されます。Profile のエフェクトリストは定義順に適用されます。
Volume のリストは既存の Priority/GUID 順に適用し、その後に Camera Profile のリストを適用します。
Camera のローカルオーバーライドは組み込み設定のみを対象とします。

Effect の作成時または **Apply & Compile** の実行時に DXC でコンパイルします。
成功したバイトコードを新しい不変 Shader snapshot として読み込んでからアセットを更新します。
コンパイルに失敗した場合は、以前の有効な snapshot を保持します。Runtime の読み込みでは
アセットが参照する生成済み `.cso` を使い、DXC は起動しません。プロジェクトをパッケージ化／
移動する際は、生成された `Assets/Shaders/Compiled/PostProcessCustom` のバイトコードも
アセットと一緒に保持してください。再コンパイルには一意なキャッシュファイルを使うため、
descriptor 保存に失敗しても、最後に保存したアセットが参照するバイトコードは置き換わりません。

エフェクトは組み込みパスと同じ線形 RGBA16F の一時ターゲット、および固定の
b0/b1/t0/t1/b2 バインディングを使用します。カスタムシェーダーからシーン深度、
モーションベクトル、任意のテクスチャ、UAV、時間履歴にはアクセスできません。
これらは後続のエフェクト段階で扱います。コンパイル済み PSO は不変 Shader snapshot ごとに
キャッシュされ、共有フルスクリーン頂点シェーダーの変更時にはトランザクション方式で再構築します。

## PostEffect Phase 6 の深度、時間的エフェクト、自動露出

被写界深度は FidelityFX DoF 1.1 を使用し、Deferred の HDR 色と深度からぼかしを計算します。
Camera の **Enable Post Effects** と **Depth of Field Enabled** の override と値を有効にします。
**Focus Distance** はワールド単位（レンズ計算では 1 単位＝1 m と仮定）、
**Focal Length (mm)** と **F-Stop** は薄レンズの焦点距離と絞り、
**Maximum Blur** は表示解像度での最大ぼけ半径（ピクセル）です。センサー高さは 24 mm で固定し、
カメラの視野角とは連動しません。Volume と Camera の Weight は元画像と処理結果の寄与を制御します。
旧 Focus Range の override は 1080p を基準に F-Stop へ近似移行し、ログに警告を出します。旧方式とは見た目が
一致しないため、既存の Scene／Profile の設定を確認してください。

DoF は FSR Upscaling、TAA、トーンマッピングより前の内部解像度で実行されます。
時間的に安定化した入力を SDK が推奨するため、動きや細線にちらつきが生じる場合があります。
深度を書かない透明物は背景の深度を使ってぼけます。Forward、`Nothing` clear mode、
G-Buffer デバッグ表示では適用されません。全画面透視カメラ以外や内部解像度が 16×16 未満では
適用せず警告します。解像度または Maximum Blur の変更時は GPU の完了を待ってコンテキストを
再作成するため、Volume による毎フレームの Maximum Blur 補間は負荷が高くなります。
時間的アンチエイリアスは Deferred projection を jitter させ、G-Buffer の motion vector を使って
Camera ごとの HDR 履歴を再投影し、深度で disocclusion を排除したうえで、現在の 3x3 色近傍に
履歴を clamp します。Motion blur は同じ velocity buffer に沿ってサンプリングし、深度の不連続を
またぐサンプルを除外します。どちらの時間的エフェクトも Deferred レンダリングが必要です。
`CameraComponent::resetTemporalHistory` で Camera cut による履歴を無効化できます。
リサイズ、カメラ切り替え、TAA 無効化でもリセットされます。Camera の near/far plane と
projection type は不変の PostEffect snapshot に保存されます。

自動露出は、Camera viewport 内の画素を重み付き縮小チェーンで集計し、現在フレームの HDR 対数平均輝度を計算します。
輝度の集約は Compute Shader で行い、16×16 画素ごとに従来の 2×2 縮小を4段まとめます。
一時画像には RGBA32F typed UAV store の対応が必要です。Compute 化による高速化は保証されません。
奇数サイズや分割 viewport でも各画素を一度ずつ評価し、縮小端の画素を過大評価しません。
この値と key、compensation、最小／最大値から EV を算出します。Phase 7 では明るくする速度と暗くする速度を
分けた、Camera ごとの時間適応が追加されます。算出値は HDR 縮小と Bloom の後、トーンマッピング時に
適用されます。

旧 PostEffect の画面空間 Fog はランタイム設定と描画処理から削除されています。後続フィールド ID を
変更せず古い Profile を読み込めるよう、FlatBuffers のフィールドは予約 wire slot として保持します。
Profile 保存時にはこれらの旧 slot に中立値を書き込みます。シーン単位の Volumetric Fog は
別の Rendering Component として実装されています。

## PostEffect Phase 7 の時間的露出履歴

自動露出は GPU 上の適応済み EV を ping-pong 1x1 履歴テクスチャに保持します。各フレームで
現在の対数平均 target に向けて、次の式で近づけます。
`1 - exp(-speed * deltaTime)` で目標に近づけます。EV が上昇する場合は明るくする速度を、
EV が低下する場合は暗くする速度を選びます。delta が 0 の場合、有効な履歴は固定されます。
初回サンプルは直ちに初期化されるため、起動時に任意の露出からフェードすることはありません。
履歴はアクティブ Camera の GameObject GUID に関連付けられ、Camera の切り替え、Camera cut、自動露出の停止、
render target の解放／リサイズ時に無効化されます。これにより readback の停滞や、別 Camera への
古い露出の漏れを防ぎます。

2つの速度は Profile/Volume/Camera で編集可能な設定で、露出上昇は毎秒 3.0、露出低下は毎秒 1.0
が既定値です。Phase 7 のフィールドを持たない古い Camera v4 と Profile v3 payload は、
これらの既定値で読み込みます。Phase 8 で追加された Bloom Size Scale がない Phase 7 の
Camera v5 と Profile v4 payload も、その既定値で読み込みます。delta time はアクティブ Camera の
simulation update から取得するため、simulation を一時停止すると露出履歴も停止します。

## Runtime と Play の動作

Runtime の起動には保存済み Scene が必要です。引数が無効、または Scene を読み込めない場合は
ログを出力し、0 以外のコードで終了します。Runtime はコンパイル済みシェーダーを読み込み、
ImGui、エディターパネル、エディターグリッドを使わずウィンドウへ直接描画します。
これは配布用ビルド／パッケージングシステムではありません。

エディターのメニューバーで **Play** を押すと、管理対象の全 Scene と persistent object を
メモリ内に複製します。ゲームプレイのコールバック、physics、アニメーションは Play 中のみ
実行されます。**Pause** は描画を継続したままゲームプレイとシミュレーション時間を停止します。
**Step** は Update を1回、固定時間の physics/FixedUpdate を1回、LateUpdate を1回進めた後、
一時停止状態に戻ります。**Stop** はランタイムオブジェクトを破棄し、元のエディター Scene、
persistent object、カメラ、選択状態を復元します。Play 中にエディターを閉じた場合も、
分離セッションを破棄します。

編集中は、アクティブオブジェクト上で有効な Animator が、ゲーム Play を開始せずに
スケールされていないフレーム時間でアニメーションをプレビューします。Animator Inspector の
Play/Pause、クリップ選択、速度設定でプレビューを制御します。アクティブ Scene と persistent
object の両方をプレビューします。ゲームの Play/Pause/Step は従来のシミュレーション時間を
維持し、ゲーム Play を一時停止してもエディターのプレビューは進行しません。

Play 中も Hierarchy と Inspector は有効で、選択、生成、削除、複製、コンポーネント設定の変更を
Play 用の一時 Scene に適用できます。Hierarchy と Inspector にランタイムオブジェクトへの変更が
一時的であることを表示します。Stop するとこれらの変更は破棄され、編集開始前の Scene と選択状態に戻ります。
Scene の新規作成／読み込み／保存、Prefab 保存、Transform gizmo は Play 中は無効です。
共有アセットなど Scene 外の変更は、Play 停止時に自動では元に戻りません。
ゲームプレイで
keyboard/mouse/gamepad 入力を受け取るには **Game** view をクリックします。別パネルを選択するか
ウィンドウのフォーカスを失うと、一時入力をクリアして振動を停止します。
エディターカメラの移動は編集中のみ動作します。アニメーションプレビューはゲームプレイの
Awake/Start/Update/FixedUpdate/LateUpdate コールバックを実行せず、physics actor も有効化しません。

編集中の **Game** view では、表示中のモデルまたは Terrain を左クリックすると最も手前の
GameObject を選択して Inspector に表示します。Ctrl を押しながらクリックすると Hierarchy と同じ
複数選択を切り替え、背景クリックでは選択を解除します。Transform gizmo の操作中と Terrain の
Sculpt モード中は選択せず、Play 中はゲーム入力を優先します。Collider は不要です。
モデルは現在のアニメーション姿勢の基本メッシュ、Terrain は適用済み高さデータで判定します。
マテリアルの透明部分、描画 LOD、パーティクル、Terrain の植生は判定に反映されません。
GPU Terrain の CPU 高さスナップショットがまだない場合は選択を保留し、Hierarchy に案内を表示します。
準備完了後に再度クリックしてください。取得失敗時は Terrain Inspector の
**Refresh CPU Height Snapshot** で再試行できます。

コンポーネントは `Component::copyConfigurationTo` を通じて設定を複製します。
既定ではバージョン付き payload のシリアライズを使います。未保存のメモリアセットを参照する
設定では、この関数をオーバーライドしてください。複製間で可変ランタイム状態を共有してはいけません。
GameObject GUID 参照は、ライフサイクルコールバック開始前に、構築後の全複製 Scene を横断して
解決されます。不変の model、material、animation、physics アセットは共有されます。
Play はグローバルアセットの編集、ゲームプレイが書き込んだファイル、static 変数を元に戻す
undo トランザクションではありません。

Camera 設定と Main Camera の優先設定は、バージョン付き FlatBuffers payload に保存されます。
現行 Camera payload version 7 のみを読み込みます。

## FBX アニメーションのインポート

FBX animation stack は秒単位で 60-120 Hz にサンプリングされます。各 stack 内の全チャンネルは
同じサンプリングスケジュールを共有します。float と ozz の `time * inverseDuration` 比率へ
変換した後もキー時刻は厳密に増加します。直前のグリッドサンプルが同じ float 時刻または正規化比率に
丸められる場合でも、最後のキーは FBX の正確な終端を一度だけサンプリングします。
アニメーション変換失敗時はクリップを報告し、キー時刻が無効な場合は joint、track type、
key index、直前の時刻、duration、正規化比率も報告します。無効なクリップはモデルから黙って
除外せず、拒否します。
すべてのアニメーションレイヤーにある平行移動、回転、スケールのカーブでは、入出力微分値が
有限でない三次補間区間を、インポート後の Scene 内に限って線形補間へ変更します。
修復した各カーブについて、クリップ、ノード、コンポーネント、区間数、最初に影響する時刻を
示す警告を出力します。有限値の三次補間区間と定数／線形補間は変更しません。
元の FBX ファイルも書き換えません。キー値またはサンプリング後の変換値が有限でない場合は、
単位変換に置き換えずインポートを失敗させます。
クリップ変換では、有限でない／無効な回転、および ozz が扱える有限な半精度範囲を超える
平行移動／スケール値も拒否します。Runtime 評価で有限でない、または特異な skinning palette を
公開することはありません。代わりに最後に有効だったポーズを保持してエラーを記録します。
以前にインポートしたアニメーションデータを修復するには、エンジン更新後に FBX を再インポート
してください。保存済みクリップは自動修復されません。

再サンプリングの前に、FBX SDK のフィルターを使って Euler 回転カーブをアンラップし、
各ノードの回転順序を考慮します。これにより、359度から0度への折り返しが意図しない一周として
補間されることを防ぎます。欠落した軸にはチャンネルの既定値を使い、Quaternion 補間のノードには
Euler フィルターを適用しません。アンラップが必要な場合、SDK は user/break tangent を
auto tangent として再計算し、インポーターは影響を受けたノードを記録します。
これは連続する最短の Euler 経路を使うため、隣接キー間で180度を超える意図的な回転には
中間キーが必要です。接線の修復と同様、この修正を反映するには保存済みアニメーションデータを
再インポートしてください。

## アニメーションごとのコンポーネント設定

Animator の **Animation Clips** リストから行を選択し、そのクリップの **Animation Name**、
**Speed**、**Playback Mode**、**Apply Root Motion** を編集します。クリップを切り替えても
個別の設定が保持されます。新規クリップの速度は1、Root Motion は無効です。
速度0では時刻が停止し、負の速度では逆再生します。有限でない速度と空の名前は拒否されます。
名前はコンポーネント内だけで使う表示名であり、ファイル名や共有アセット名は変更しません。
設定は名前ではなく Clip GUID で識別するため、表示名の重複は許可されます。

クリップ設定を保持するには **Scene/Prefab** を保存してください。Play 用の複製は設定をコピーしますが、
可変設定を共有しません。同じ Model を使う別々のオブジェクトに、異なる名前、速度、
Root Motion の有効状態を設定できます。**Root Motion Joint** はコンポーネント全体で共通の
Skeleton 設定です。

**Playback Mode** では、端点で停止する **Once**、繰り返す **Loop**、
前後に往復する **Ping Pong** を選択します。モードはコンポーネントごとに設定され、
共有 Clip アセットや Controller の状態は変更されません。モード変更時は現在の表示ポーズと
再生／一時停止状態を維持し、サイクル数をリセットして Ping Pong の外向き区間を使います。
古い payload は各 Clip アセットのモードを引き継ぎます。

**Seek** スライダーは正規化位置をただちにプレビューし、再生を一時停止します。
`seek()` API は再生／一時停止状態を維持しますが、Inspector はスクラブ成功後に明示的に停止します。
**Stop** は最初のアニメーションポーズに戻って一時停止し (Skeleton の bind pose には戻りません)、
**Rewind** は再生／一時停止状態を維持したまま同じポーズに戻ります。これらの操作で
GameObject に Root Motion の移動や回転を適用することはありません。**Play** は現在位置から再開し、
Ping Pong の移動方向も維持します。再生が終了した Once は、速度の符号に応じた端点から再開します。
速度が0の場合は時刻を進めません。

**Previous Frame**／**Next Frame** は元データに保存されたサンプリング間隔を1つ進み、
一時停止してポーズをただちに反映します。間隔は Clip 内の等間隔な ozz 時刻から復元され、
末尾だけ短い間隔も考慮されます。端点のみのクリップなど、保存キーから一定のサンプルレートを
判断できない場合は 1/30 秒を使います。ソースファイルは読み込みません。フレーム移動は再生速度と
Ping Pong の方向を無視し、折り返さず両端で停止します。また Root Motion で GameObject を動かしません。

各クリップには **Root Translation X / Y / Z** と **Root Rotation** のフラグも保存されます。
水平移動では X/Z を有効、Y を無効にします。回転だけを使う場合は3軸の平行移動をすべて無効にします。
これらは GameObject のワールド変換前の Model ローカル軸であり、ワールド空間の移動制約ではありません。
無効にした成分も破棄せず、アニメーションポーズに残します。Loop や逆再生を含め、Root Motion の
抽出とポーズからの除去を計算する前に軌跡をフィルターします。フラグを変更しても GameObject は
移動せず、新しい抽出設定でポーズを再評価します。**Apply Root Motion** は抽出全体の
有効／無効を切り替えます。各フラグはクリップごとの設定で、Scene/Prefab payload v5 に保存され、
Play 用複製にもコピーされます。payload v5 と v6 を読み込み、v1-v4 は拒否します。

**Initial Animation** はゲームの Play 開始時に使うクリップを選びます。**Selected Animation** は
保存済み／エディター上の選択を使い、新しく設定した Animator では Model の先頭クリップを使います。
**Play Automatically** は再生を開始するか、最初のポーズで一時停止するかを制御します。
起動時は、エディターのスクラブやプレビューの Pause/Play にかかわらず、常に正規化時刻0から始まります。
これらの設定を変えても現在のエディタープレビューには影響しません。明示的に指定した初期クリップを
削除すると **Selected Animation** に戻ります。Scene/Prefab payload v6 と Play 用複製はこれらの設定を
保持します。初期クリップがない、または参照先が不正な場合はログに記録し、別のクリップへ黙って置き換えません。

### Animator Controller とアニメーションイベント

メニューの **Animator Controller** でグラフを作成・編集できます。**New...** で
保存済み Skeleton (`.skel` / `.skeleton`) または Model (`.model` / `.mdl`) を選び、
キャンバスの右クリックから State を追加します。各 State には同じ Skeleton の保存済み `.anim`
または選択した Model の Clip を指定してください。Model に Skeleton と Clip の GUID が保存されていない
場合は先に Model を保存してください。既存 Controller の編集時は **Select Model Clips...** で
Model 内の Clip を選択できます。
State を選んで **Create Transition**、続いて接続先をクリックすると遷移を追加できます。
右クリックの **Link from Any State** からは任意の State に共通する遷移を追加できます。
遷移の所要秒数、Exit Time、条件、評価順序と、Float/Int/Bool/Trigger パラメーターを右側で
編集します。State はドラッグで移動でき、中ボタンのドラッグで移動、ホイールで拡大縮小できます。
位置は Controller に保存されます。**Save Controller** は検証後に保存し、既存の再生インスタンスは
次の更新で Controller の新しい snapshot に再接続します。

State の **Shared Clip Events** では、保存済み Clip のイベント時刻と数値 ID を編集し、
**Save Clip Events** で Controller とは別に保存します。同じ Clip を使うすべての Controller に
反映されます。外部で変更された Clip は上書きせず、エラーとして表示します。Model に埋め込まれた
Clip は **Export Clip...** で `Assets` 内に `.anim` として保存・登録してからイベントを編集します。
登録後は Model 読込時も同じ GUID の登録済み Clip を優先します。
未保存の Controller または Clip イベントがある間は新規作成・別ファイルの読込ができないため、
先に保存するか、それぞれの **Discard** で編集を破棄してください。

Animator の **Drop .animcontroller asset here** または **Browse Animator Controller...** から、
同じ Skeleton を使う `.animcontroller` アセットを割り当てられます。Inspector は現在 State、
遷移ブレンドの進捗、再生速度、Root Motion、Controller パラメーターを表示／操作します。
**Preview State** で選んだ State を即時プレビューできます。Float/Int/Bool パラメーターは
`AnimatorComponent::setFloat` / `setInt` / `setBool`、Trigger は `setTrigger` でゲームコードから設定します。
Controller の遷移条件は AND 評価され、Ozz BlendingJob で遷移時間にわたって姿勢をブレンドします。
Trigger は成立した遷移で消費されます。

ゲーム側は移動速度を Float、接地状態を Bool、ジャンプ／攻撃入力を Trigger に結び付けます。
攻撃の開始／終了イベントIDを `consumeAnimationEvent` で受け取り、対応するフレームで Hitbox を
有効化／無効化してください。アニメーション評価は Component 更新後に行われるため、取得したイベントは
次のゲーム更新で処理します。Root Motion を有効にした場合は Animator が移動を所有し、
CharacterController の衝突結果を通してTransformへ反映します。

クリップの `AnimationEvent` は正規化時刻を順方向・逆方向・Loop・Ping Pong を含めて横切った際に
イベントIDをキューへ追加します。成功したアニメーション評価の後、ゲームコードは
`AnimatorComponent::consumeAnimationEvent` を繰り返し呼び出してIDを取得できます。攻撃開始／終了などの
イベントIDで当たり判定を有効化・解除すればアニメーションと同期できます。遷移中は両方の有効な
クリップのイベントを配信します。1回の評価で配信できるイベントは最大1024件、未取得キューは最大4096件です。

Root Motion は Controller 再生でも利用できます。有効な CharacterController があれば衝突付き移動を行い、
ゲーム側から移動量を重ねて適用しないでください。Dynamic Rigidbody との併用はできません。
Scene/Prefab payload v6 は Controller GUID/Path、stateのClip参照、再生設定を保存し、
v5 payload は従来のClip再生として読み込みます。v1-v4 は拒否します。

## 汎用 State Machine

**Window > State Machine** を開き、**New** または **Open** を選択します。
GameObject の **State Machine** コンポーネントに割り当てる前に、グラフを `.statemachine`
アセットとして保存してください。Runtime ではグラフアセットを共有し、不変に保ちます。
各コンポーネントのインスタンスは現在の状態、パラメーター値、イベントキューを個別に所有します。
コンポーネント payload が保存するのはアセット GUID／パスと任意の開始状態上書きであり、
グラフ本体や一時的な Runtime 状態ではありません。

キャンバスのコンテキストメニューから **Add State** を選び、ノードをドラッグして配置します。
中ボタンでパン、ホイールでズームできます。状態を選び **Link from this state** を選択してから
遷移先ノードをクリックすると遷移を作成できます。既定状態を設定し、Float/Int/Bool/Trigger
パラメーターを追加したうえで、Inspector から遷移イベントと条件を設定します。
1つの遷移にある条件は AND で評価します。条件に一致した outgoing 遷移のうち、
数値 priority が最も小さいものを選びます。同値ならアセット内の順序で決まり、1回の update で
実行する遷移は最大1つです。イベントも条件もない遷移は無条件です。
入力イベントは一致する遷移が実行されるまでキューに残り、Trigger パラメーターは選択された遷移が
消費した場合にのみリセットされます。

状態には **On Enter** と **On Exit** アクションを設定できます。**Emit Event** は名前付きの出力を
キューに入れ、ゲームプレイコンポーネントは `StateMachineComponent::consumeEvent` で取得できます。
外部コードは `sendEvent` で遷移入力イベントをキューに入れるか、ID を指定して型付きパラメーターを
更新できます。**Play Animation Clip** は保存済み `.anim` 参照を読み込み、同じ GameObject の
Animator に再生を依頼します。Animator には互換性のある Skeleton が必要です。このアクションでは
クロスフェードせずクリップを切り替えます。独自の C++ アクションは
`StateMachineActionRegistry::registerType` で登録できます。アセットには安定した型名と payload bytes
のみを保存し、実行可能ポインターは保存しません。必要に応じて payload validator と
エディター callback を登録してください。未知の独自型はアセット読み込み時に保持され、
実行しようとした際に報告されます。

保存前にエディターが ID、状態／パラメーター参照、条件型、アクションデータ、既定状態を検証します。
編集後はグラフを保存してください。未保存グラフは Scene や Prefab から参照できません。

## アニメーションの削除

Animator の **Animation Clips** リストでアニメーションを選択し、行を右クリックして
**Delete Animation** を選択します。残す場合は **Cancel** を選ぶかメニューを閉じます。
従来の削除ボタンは使用しません。

削除時には Model のクリップ参照と埋め込みアニメーショントラックの両方を取り除き、
再生状態をクリアする前に `.model`／`.mdl` アセットをアトミックに保存します。
保存に失敗した場合はアニメーションと再生状態を変更せず、エラーを報告します。
インポート直後または未保存の Model の場合は、先に Model Renderer の **Save Model As...** で
`.model`／`.mdl` を保存してください。元のインポートファイルは書き換えません。
Model アセットは共有されるため、更新したクリップ一覧は今後の読み込みや、同じ Model を使う
他のオブジェクトにも適用されます。別ファイルの `.anim` は削除しません。
Animator の選択解除状態を保持するには、編集後に Scene/Prefab を保存してください。

## Animator の root motion

選択したアニメーションで **Apply Root Motion** を有効にすると、Model 空間の XYZ 平行移動と
完全な回転を抽出します。**Root Motion Joint** は名前が完全一致する joint を選択します。
既定の **First Root** は Skeleton の joint 0 を選びます。FBX には静的な Scene/group root が
含まれることが多いため、その場合は実際にアニメーションする root／hips joint を選んでください。
これは humanoid retargeting ではありません。抽出の有効／無効は選択クリップの
コンポーネント内設定で制御し、クリップ既存の `applyRootMotion` metadata は追加の有効条件ではありません。

抽出を有効にした時点の評価済みポーズを基準に、選択 joint の剛体変換を測定します。
復元／シーク後の時刻やブレンド済みポーズも対象です。クリップと Skeleton の rest pose が異なる場合も、
有効化時には作成者が設定した初期位置と向きを維持します。抽出 joint を変更した場合も、
現在表示中のポーズを維持します。移動を評価済みポーズ全体から取り除くため、GameObject を
移動してもアニメーションが二重に適用されません。アニメーションによるスケールはポーズに残ります。
選択 joint の変換は有限かつ非特異な TRS でなければなりません。shear を含む変換は近似せず拒否し、
ログに記録します。剛体逆行列では affine 行列の最終列を厳密に保持し、animated-bounds 検証は
緩和しません。

Loop ではクリップ端点をまたぐ剛体軌跡を延長し、向きの変化、1回の update 中の複数周回、
逆再生にも対応します。PingPong は軌跡を逆にたどり、Once は端点で停止します。
Seek、状態変更、rebind、一時停止、Root Motion 有効化では、クリップの初期オフセットを
移動量として適用しません。クロスフェードでは無関係な絶対クリップ位置の差ではなく、
状態ごとの移動量をフレーム平均の遷移 weight でブレンドします (fade 終了をまたぐフレームも含みます)。
回転には最短経路の quaternion 補間を使います。精度は ozz の圧縮キーと推定サンプリング補間に依存します。

Play/Step 中の移動は、すべての Animator worker の join 後、physics／late update より前に、
ゲーム更新スレッドで適用されます。平行移動は現在のワールド回転とスケールに従い、
親変換を通じてローカル空間へ戻します。回転はオブジェクトのワールド座標系で合成し、
オブジェクトのスケールを変えずにエンジンの親合成規約でローカル回転へ変換します。
オブジェクトまたは親の変換が特異な場合はログに記録して拒否します。
ポーズ snapshot を利用できない場合、Root Motion のアニメーション時刻を進めず、
移動量も失いません。

有効な CharacterController がある場合、Transform を瞬間移動させる代わりに衝突解決済みの移動を
適用します。作成時から GameObject 原点は**足元**を表し、1 mm 固定しきい値未満の移動も
切り捨てません。Transform／親の位置が明示的に変更された場合、次の衝突解決移動の前に
controller の足元を同期します。GameObject にはアニメーション回転を適用しますが、カプセルは
ワールド上方向を維持します。Root Motion は重力を加えず、他の移動スクリプトの移動量は加算されます。
Physics が一時停止中または利用できない場合、controller の移動は拒否され、Transform への
フォールバック移動は行いません。Dynamic Rigidbody は明示的に非対応です。Kinematic Rigidbody は
既存の physics 同期に従って Transform に追従します。有効な controller と Rigidbody は併用できません。
有効な controller がない場合は Transform を使い、static collider は通常の physics 同期に従います。

編集時のプレビューでは、ポーズから Root Motion を取り除きますが、Scene オブジェクトは移動しません。

Animator payload v5 と Play 用複製はクリップごとの設定と選択 joint を保持します。
v1 payload も読み込め、既定値は First Root です。Runtime の移動量は一時データであり、
保存も読み込み後の再生もされません。

## Foot IK（ozz-animation と PhysX）

Model Renderer、Animator の順に追加して Skeleton とクリップを設定し、**Foot IK** を追加します。
**Left Foot / Right Foot** で Hip、Knee、Ankle を選択してください。脚は
Hip → Knee → Ankle の祖先チェーンであり、左右の Hip のサブツリーは独立している必要があります。
片脚だけの使用も可能です。空または未完成の設定は保存できますが、未完成・不正なリグは
Inspector とログで通知し、通常のアニメーション姿勢を表示します。

- ボーンを選択した後、**Set axes from rest pose** で左右それぞれのローカル軸を設定できます。
  Y-up、+Z-forward のニュートラルな Rest Pose を基準に、膝の曲げ方向と足の上・前方向を
  逆変換して求めます。膝が直線なら +Z を優先する曲げ方向に使います。
  左右でボーンの軸が反転しているリグにも対応し、斜めの軸は `(custom)` と数値で表示します。
  推定できないリグはログ付きで拒否し、軸を変更しません。既存設定を自動で上書きすることはありません。
  Rest Pose が寝ている・特殊な向きの場合は手動設定してください。Play 中だけの変更は
  Stop 時に戻るので、編集モードで設定して Scene/Prefab を保存してください。
- **Knee hinge axis** は膝のローカル回転軸です。ozz の規約では正の回転で膝の角度が開きます。
  **Knee pole axis** は Rest Pose の膝ローカル空間で曲げ方向を指定します。
  リグ解決時に Hip の親の Rest Pose 空間へ変換し、再生中はその親に追随させます。
  膝自身の回転に Pole を追随させると、脚を曲げた際にターゲット方向と平行になり、
  曲げ面が反転するためです。親のない Hip はモデル空間を基準にします。
  軸はモデル依存です。既定の -X / +Z をそのまま全モデルに使わないでください。
- **Foot up axis / Foot forward axis** は足のローカル上方向と前方向です。
  互いに直交する軸を設定します。`IKTwoBoneJob` で脚を補正した後、
  `IKAimJob` で上方向を地面法線へ向け、アニメーションの足の進行方向を維持します。
  前方向は、未補正の足の上方向をワールド上方向へ合わせる最短回転で復元してから、
  ワールド上方向を地面法線へ合わせる回転で運びます。単純な地面への投影や、
  足の上方向から地面法線への直接回転は、足が立つ姿勢や急斜面で向きが反転するためです。
  補正率はこの二段階の回転それぞれへ適用してから、最終的な上・前方向を `IKAimJob` へ
  渡します。合成した180°付近の足首回転を一度だけブレンドすると、接地の減衰中に
  回転経路が反転するためです。
- レイはワールド +Y を上方向として、未補正の足首の **Ray height** 上から
  **Ray depth** 下まで照会します。自分自身の GameObject と Trigger は除外し、
  **Ground layer mask / Include dynamic ground** を適用します。
- **Sole height** はワールド単位での足首から足裏までの距離です。斜面では法線方向の
  クリアランスを確保しながら足首をレイ上に保ちます。**Max ground slope** より急な斜面、
  裏面、**Max foot adjustment** を超える地面は接地として扱いません。
- **Automatic foot contact** は既定で有効です。未補正の足首が接地ターゲットより
  **Contact fade distance**（既定 0.15 ワールド単位）以上高いと補正を外し、
  近づくにつれて滑らかに強くします。足裏の上方向とワールド上方向・平滑化した地面法線の角度がともに 60°以下なら
  向きによる減衰はなく、60～90°で減衰し、足裏が地面を向かない遊脚は補正しません。
  脚・足首・骨盤の接地ウェイトに共通して適用し、空中の足を地面へ引き寄せたり
  大きく反転させたりするのを防ぎます。OFF では従来どおりレイの有効範囲全体で補正します。
  ただし有効な地面に対して足首が接地ターゲットを下回る場合は、位置の押し上げを別途適用します。
  接地フェード・目標位置の平滑化・骨盤の下降で足首が地面へ沈まないようにし、
  この押し上げでは足首の向きを強制変更しません。`IK weight / Leg weight` による
  明示的な減衰・無効化は押し上げにも反映し、到達不能な姿勢は脚の長さの範囲に制限されます。
- **IK weight / Leg weight** は補正率です。ジャンプやクリップ固有の接地フェーズはゲーム側から
  `setLegWeight(0, weight)`（左）／`setLegWeight(1, weight)`（右）で補正率を下げてください。
  `setWeight` は全体の補正率を変更します。これらは接地の平滑化状態を維持し、
  設定全体を差し替える `setSettings` と異なり、リグの再解決を発生させません。
  自動判定は距離と足裏方向による近似であり、クリップの接地イベント解析や
  足のワールド位置固定は行いません。**Soften** は伸び切る直前の脚の緩和率です。
- **Visual pelvis correction** は最も下がる足に合わせて姿勢全体を下げ、
  **Max pelvis drop** で制限します。GameObject、CharacterController、Collider は動かしません。
  到達不能なターゲットへ脚を伸縮して合わせることもありません。
- **Response speed** は補正と接地解除の指数平滑化速度です。0 なら即時反映します。
  接地しなくなった足は補正率を減衰させて元の姿勢に戻します。
  設定変更・Skeleton 変更・無効化時に平滑化状態をリセットします。

IK は全 Animator worker の同期と全 Root Motion 適用の後にゲーム更新スレッドで実行します。
未補正姿勢を保持した専用バッファを使い、補正後に全子孫の `LocalToModelJob` を再実行して
immutable skinning snapshot を公開します。worker は未補正の skinning 変換を検証してから
Root Motion 差分を確定し、Snapshot の最終公開だけを IK 後へ遅延します。通常再生・一時停止に
補正が累積しません。編集中のアニメーションプレビューの評価経路にも適用しますが、
照会対象は PhysX ワールドに登録済みの Collider のみです。編集時のプレビューのために
ゲームプレイの物理 Lifecycle を起動することはありません。Play Pause は表示を凍結します。
ワールド変換は正の均等スケールで shear がないことが必要です。非対応の変換はログ付きで拒否します。
Scene/Prefab と Play 複製は専用 payload v2 で設定だけを保持し、接地状態は保存しません。
payload version 2 のみを読み込み、version 1 は拒否します。

## Look At（ozz-animation）

Animator と同じ GameObject に **Look At** を追加し、注視方向を持つ **End joint** と、
その祖先の **Root joint** を選択します。同じジョイントを選ぶと単一ジョイントを補正します。
二つの間のすべての親ジョイントが対象です。**Target (world)** はワールド座標の注視点で、
ゲームからは `setTarget(position)` で毎フレーム更新できます。対象 GameObject への参照は
保持しないため、追跡する場合はそのワールド位置を渡してください。

**Forward** は End のローカル前方向、**Up** は各ジョイントのローカル上方向です。
互いに直交する単位軸をリグに合わせて設定し、**Eye offset** は End ローカル座標の
注視開始位置を指定します。**Weight** は全体の補正率、**Joint weight** は末端から
祖先へ補正を分配する割合です。最も祖先のジョイントには全体 Weight を適用します。
ワールド +Y を姿勢の上方向として使用するため、注視方向が真上・真下付近では回転面が
不安定になり得ます。ターゲットが近すぎてオフセットから到達不能な場合や不正なリグは
ログと Inspector に通知し、補正を適用しません。ワールド変換は正の均等スケールで
shear がないことが必要です。

全 Animator と Root Motion の処理後、Foot IK の後に Look At を評価し、成功した補正を
まとめて一度だけ描画用スナップショットに公開します。未補正姿勢や Root Motion は
変更せず、毎フレームの補正は累積しません。Look At が失敗した場合でも正常な Foot IK は
維持されます。編集プレビューにも適用し、Scene/Prefab と Play 複製には設定を保存します。

# Image Based Light

GameObject に **Image Based Light** を追加すると、同梱 HDR 環境からの間接光を使用します。
**Intensity** は線形の輝度倍率、**Rotation** はワールド Y 軸周りの回転角（度）です。
**Show Background** を有効にすると、Deferred Rendering で Camera の Clear Mode が Skybox のとき
同じ HDR を背景に表示します。Forward Rendering の背景は従来どおりです。
設定は Scene／Prefab と Play の複製に保存されます。複数の有効なコンポーネントがある場合は、
Scene の走査順で最初のものだけを使用し、ログに記録します。

拡散照度と GGX Split-Sum 鏡面反射を、不透明の Deferred と透明の Forward に適用します。
IBL がない場合は従来の ambient に戻ります。これは固定環境による近似であり、Lumen、
反射プローブ、局所遮蔽や室内への光漏れの解決、複数散乱補償には対応していません。
マテリアルの AO は間接光に適用され、鏡面遮蔽は近似です。
HDR 背景は大気の空を置き換え、その上に雲と霧を合成します。HDR に太陽が写っている場合、
Directional Light との二重計上に注意してください。

同梱環境は Poly Haven の [Kloppenheim 06](https://polyhaven.com/a/kloppenheim_06)
（[CC0](https://polyhaven.com/license)）です。Radiance HDR の線形 RGB から作成した
RGBA16F DDS を使用し、sRGB 変換は行いません。環境の変更は実行時 UI ではなく、
以下のベイクで `Assets\IBL\Kloppenheim06` の4つの DDS を差し替えます。
入力は `-Y ... +X ...` 配向の Radiance RLE HDR に対応します。非常に小さく明るい光源では、
直接 HDR をサンプリングするためノイズや継ぎ目が生じる場合があります。

```powershell
python -m pip install numpy
python Tools\IBL\BakeIbl.py Assets\IBL\Kloppenheim06\source.hdr Assets\IBL\Kloppenheim06
```

既定では environment／prefiltered は 256、irradiance は 32、BRDF LUT は 256、
積分サンプルは 1024 です。`--size`、`--irradiance-size`、`--lut-size`、`--samples` で変更できます。
環境テクスチャは Renderer の初期化時に読み込むため、差し替え後はアプリを再起動してください。
これらの DDS は IBL を使用しない Scene でも Renderer の初期化に必要です。

# Light と Directional Shadow

GameObject を作成し、Inspector で **Light** を追加します。Directional、Point、Spot のいずれかを
選択して、色と強度を設定します。Point と Spot はオブジェクトのワールド位置と Range を使います。
Directional と Spot はローカル **+Z** 方向へ光を放つため、照射方向は Transform の回転で調整します。
Spot angle は内側／外側の円錐角全体を指定します。アクティブ Scene と persistent Scene の有効な
ライトは、編集中や一時停止中も描画されます。最大32灯まで対応し、超過分はログに記録されます。
Deferred の不透明面では、ライトが16灯以上の場合、Compute Shader が 8×8 画素ごとに
可視面のワールド空間境界を集約し、Point/Spot の到達範囲と交差しないライトを除外します。
Directional は常に対象とし、Spot は保守的に Range の範囲で判定します。透明描画と
ボリュームフォグは従来どおり全ライトを評価します。効果は配置や GPU に依存します。

**Cast Shadow** が有効な最初の Directional light は、1024x1024 の depth 配列を3枚使用する
動的 Cascaded Shadow Map を所有します。カメラの near plane から Shadow Distance
（カメラの far plane より遠くには伸びません）までを3分割し、近い範囲に解像度を配分します。
透視／正射影カメラの両方に対応します。TAA jitter を除いたカメラから cascade を構築し、
light-space の投影を texel 単位に安定化します。境界の最後の10%は隣の cascade と
ブレンドし、最遠 cascade の最後の10%で影をフェードします。

各 cascade は caster bounds を light-space の横方向に保守的に照合します。
カメラ外の caster も影響し得る場合は描画し、深度範囲は receiver と提出された caster に
合わせます。影を受ける不透明面、透明面、ボリュームフォグは同じ cascade と 3x3 PCF を
使用します。**Shadow Bias** は各 receiver 範囲を基準とし、caster に合わせた深度範囲の拡張を
補正します。**Normal Bias** は第1 cascade のワールド空間量を基準に texel 幅に応じて
調整します。既存の Scene／Prefab は設定を保持しますが、見た目に応じた再調整が必要な場合があります。
アニメーション bounds の通常計算が失敗した shadow caster は頂点の低速な区間評価を試します。
この評価でも有限の bounds を保証できない場合は、誤った影を表示せずエラーを記録してフレームを失敗させます。
Renderer Statistics には cascade ごとの送信 item／三角形数が表示されます。
Deferred の **Shadow Map** 表示では **Shadow Cascade** で確認する配列を選択できます。
これらのカウントは CPU 送信数であり、GPU 実行時間ではありません。
個々の shadow caster は Model Renderer の **Cast Shadows** で制御します。Opaque と AlphaTest
マテリアルは影を落としますが、Transparent マテリアルは落としません。Point/Spot の影、
baked lighting には対応していません。Cascade 数を増やすと描画負荷も増えるため、既存方式より
軽いことは保証されません。

Scene のライトが従来のハードコードされた照射方向に置き換わります。有効なライトがない Scene は、
基本 ambient 寄与 (0.15) と emissive マテリアルのみで照らされます。既存 Scene で直接光が必要な
場合は Directional light を追加してください。Light 設定は Scene/Prefab に保存され、
分離された Play にも複製されます。

# スクリーン空間 Runtime UI

1. ルート GameObject に **Canvas** を追加し、Reference Size と Sort Order を設定します。
2. 子 GameObject に **Rect Transform** を作成します。Anchor Min/Max は親の矩形内を補間し、
   Offset Min/Max は Canvas 単位で各辺を指定します。Y 軸は下向きです。Anchor が同じ場合は
   固定サイズの矩形になり、Anchor が `(0,0)` と `(1,1)` で offset がゼロなら親全体に広がります。
3. Rect Transform の後に **UI Image**、**UI Text**、または **UI Button** を追加します。
   **UI Image** では **Browse...** をクリックし、Windows のファイルダイアログから WIC 対応画像
   (PNG/JPEG/BMP/GIF/TIFF、Unicode パスを含む) を選択します。現在の画像が初期選択され、
   キャンセル時は変更されません。**Image Path** は直接編集できます。**Clear** は Tint を変更せず
   画像パスを削除し、単色の矩形に戻します。Browse で選択した Assets 外の画像は
   `Assets\Imported\UI` にコピーし、管理台帳の ID と作業ディレクトリからの相対パスを保存します。
   Assets 内のファイルはコピーしません。Text は UTF-8 で、インストール済みフォントファミリーを使用し、
   Unicode shaping、折り返し、クリッピング、Left/Center/Right 配置に対応します。
   Button は通常、hover、pressed の色を持ちます。Image と Button を同じオブジェクトに置く場合、
   不透明な画像を操作色の上に描くのではなく、button 状態に応じて画像の tint を変えます。

Canvas は縦横比を維持して一様に拡大縮小し、Game の画像／クライアント領域の中央に配置します。
描画と hit testing は Canvas 内にクリップされます。親 RectTransform で入れ子レイアウトを構成でき、
入れ子 Canvas は独立した reference size と order を持ちます。Sort Order が大きいものと、
後から描画される兄弟が手前になります。UI はシーンジオメトリ上、エディター ImGui または
Runtime の presentation の前に描画されます。画像と text layout はキャッシュされ、
古いエントリーは UI の120フレーム後に解放されます。layout、style、リソースパスは
Scene/Prefab と Play に保存／複製されます。

Windows UI backend は D3D11On12 を介して Direct2D/DirectWrite を使用します。
一部の Windows SDK では、D3D11 共有 metadata の確認時に native DX12 resource に対する
debug layer diagnostic 916 が出ます。これは相互運用 metadata の問い合わせであり、
render target の状態／ライフタイム違反ではありません。Native image-effect pipeline では、
意図的に未バインドとしている任意の depth/stencil view に対して diagnostic 680 が出る場合もあります。
エンジンはどちらの diagnostic も抑制しません。

ボタンの **Click Event** 名を設定し、ゲームコードからハンドラーを登録します。

```cpp
Engine::RuntimeUI::instance().registerClickEvent("StartGame",
    [](Engine::GameObject& runtimeButton)
    {
        runtimeButton.setName("Started");
    });
```

名前はそれぞれ一度だけ登録し、所有するゲームシステムの破棄時に登録解除してください。
ハンドラーに渡されるのはランタイムオブジェクトであり、編集中の元オブジェクトではありません。
クロージャーから編集中のオブジェクトや Stop 時に破棄されるオブジェクトへのポインターを保持しないでください。
ハンドラーは GameUpdate で実行されます。メインスレッド限定の session/editor 操作は click callback 内で
直接実行せず、`MainThreadDispatcher::post` で投稿します。コールバック自体はシリアライズ／複製されません。
登録されていない空でないイベントをクリックするとログに記録されます。クリックとして認識されるには、
同じ有効かつ操作可能な button の内側で press と release の両方を行う必要があります。
無効な最前面 button は背後の button をブロックします。Game view／ウィンドウのフォーカス喪失、
Pause、Stop ではポインター捕捉を解除します。編集中と一時停止中のフレームでは click を dispatch しません。
キーボード／ゲームパッド操作、world-space UI、汎用レイアウトウィジェットには対応していません。

# WAV オーディオ

emitter GameObject に **Audio Source** を追加し、**WAV Path**、Volume、Pitch、Loop、
Play On Awake を設定します。**Browse...** をクリックすると Windows ファイルダイアログで
WAV ファイルを選択できます (日本語／Unicode パスに対応)。現在のファイル、または未設定時は
Assets フォルダーが初期位置です。選択時にはオーディオデバイスを開いたり再生を開始したりせず、
WAV データを検証してキャッシュします。キャンセルまたは無効な WAV の選択では、既存クリップと
再生状態を維持し、エラーをログに記録します。**Clear** は再生設定をリセットせずにクリップを削除し、
voice を停止します。**WAV Path** の直接編集も可能です。Browse で選択した Assets 外の WAV は
`Assets\Imported\Audio` にコピーし、Assets 内のファイルはコピーしません。
保存設定のパスは UTF-8 で、相対パスはアプリケーションの作業ディレクトリを
基準に解決します。WAV は mono または stereo PCM (8/16/24/32-bit) と 32-bit IEEE float、
8-192 kHz、最大512 MiB に対応します。再生前に RIFF chunk と WAVEFORMATEXTENSIBLE metadata を
検証します。圧縮オーディオ形式とストリーミングには対応していません。

## UI画像・WAVのアセット管理

Browse は既存ファイルを上書きせず、同名ファイルには番号を付けます。無効な WAV や取り込み失敗時は
既存の設定を維持します。管理対象の ID は `Assets\AssetRegistry.assetdb` に記録され、
Scene/Prefab と Play の複製にも保存されます。ファイルや台帳が欠けた場合は以前のパスへ
自動的に戻さず、Inspector とログに通知します。
欠損または不正な UI 画像は描画を省略してログに記録し、描画中は 120 フレームごとに読み込みを再試行します。

**Window > Asset Browser** は `Assets` 配下を走査し、名前／パス検索と種類フィルター、ファイル情報、
画像プレビューを表示します。走査できないファイルや再解析ポイントは無視せず、問題として表示します。
`.model`／`.mdl`／`.prefab` は Hierarchy にドラッグして配置でき、モデル、UI 画像、WAV は対応する
Inspector のドロップ先へドラッグして参照を設定できます。**Asset References** は Scene/Prefab の
既知の参照切れと走査エラーを一覧表示します。

Assets 外から新規コピーした UI画像・WAV は、元ファイルとコピーの内容が完全に一致する場合に限り、
元の絶対パスと SHA-256 をローカルの `Config\AssetSources` に記録します。この情報は配布不要で、
記録失敗時も取り込んだアセットは維持し、エラーをログに記録します。作成途中に強制終了すると
`.tmp` ファイルが残ることがあります。既存アセットは Inspector の **Link matching source...** から、
内容が完全に一致する元ファイルを明示的に登録できます。既存の記録は上書きしません。
管理済み UI画像・WAV と Model Renderer のモデル／マテリアル Inspector にある
**Check source changes** は記録時の SHA-256 と現在の元ファイル・取り込み先を
比較し、それぞれ変更・未変更・欠損を表示します。これは検査時点の結果であり、自動更新はしません。
取り込み先に別のハードリンクがある場合も警告します。
両ファイルを読み取りロックして同期的にハッシュするため、大きなファイルではエディターが待機します。
不正な記録や読み取りエラーは検査失敗としてログに表示し、どちらのファイルも変更しません。
Asset Browser はインポート元の検査結果と記録済みパスを表示します。画像は現在のエンジン既定値
（Auto 色空間、ミップ生成、圧縮許可、アルファ事前乗算なし）で読み込みます。元ファイルの再適用は、
同じ拡張子の対応画像に限り、内容検証後に管理先を原子的に置き換えます。GUID は維持し、再適用後は
読み込み済み Texture のキャッシュを更新するためアプリケーションの再起動が必要です。追加ハードリンクが
あるファイル、WAV、Model、Material は再適用しません。再適用と記録更新の途中で失敗した場合は元ファイルへ
戻し、復旧できない場合はバックアップの場所をログに記録します。形式別のインポート設定はまだ永続化されません。

Model Renderer の **Import Model...** と Material Slot の **Import Material...** は、
`.model`／`.mdl` と `.mat`／`.material` を取り込みます。
Assets 外のファイルはそれぞれ `Assets\Imported\Models`／`Materials` に上書きせずコピーし、
モデルには台帳の ID を付与し、マテリアルは元の GUID を台帳に登録します。
Assets 内のファイルに限り、台帳の ID とパスが一致し画像として検証できたテクスチャ参照も受け付けます。
Assets 内のモデルは、台帳の ID とパスが一致するマテリアルも参照できます。スロットの埋め込みコピーは
参照先と完全に一致する場合のみ受け付けます。Terrain を含むマテリアルのテクスチャは、全レイヤーについて
台帳の ID・パスと画像の妥当性を検証します。
外部クリップ参照や保存済みアニメーション GUID を持たず、スケルトンとアニメーションが
モデルに埋め込まれている場合は、構築可能性とロード済み GUID の競合を検査して取り込みます。
この場合のスケルトン・クリップの実行時 GUID はモデルの絶対パスから生成されるため、
別 PC や移動後も同一 ID になることは保証されません。これらの ID を別アセットから永続参照する用途には
まだ使用しないでください。通常のモデル参照 ID とは別です。
Assets 内のモデルが外部クリップを参照する場合は、埋め込みスケルトンと保存済み GUID があり、
全クリップが Assets 内で台帳に登録済みである場合に限り取り込めます。クリップの GUID、
スケルトン GUID・署名・トラック数を確認し、ロード済みアニメーションや他のモデルとの GUID 重複は拒否します。
Animator の **Register Clip** で Assets 内の保存済みクリップを台帳に登録でき、登録後は
**Move / Rename...** を利用できます。モデル、Animator、ステートマシンのクリップ参照は登録済み GUID
から現在のパスを解決します。登録されていない従来のクリップは保存されたパスを使用します。
登録先が欠損した場合は古いパスへフォールバックしません。エクスプローラー等による直接移動は追跡しません。
Assets 外の標準マテリアルは、各テクスチャに GUID とパスがあり、既存アセット・キャッシュと
競合しない場合、複数のテクスチャをまとめて取り込めます。同じ GUID・ファイルの重複参照は共有します。
元ファイルは変更せず、コピー先の既存ファイルを上書きしません。テクスチャの参照パスはコピー先へ変更し、
マテリアルとテクスチャの GUID は一回の台帳更新で登録します。

取り込みは `Config\AssetImportPending` に準備してから `Assets\Imported\MaterialBundles` へ公開します。
準備が完了した後に中断した場合は、元マテリアルをもう一度取り込むと復旧を試みます。
元ファイル・テクスチャとコピーの SHA-256 を確認し、変更や GUID の競合がある場合は復旧せず
ログに通知します。コピー途中など準備未完了のディレクトリは自動削除せず、再取り込み時にログで
通知します。内容を確認してから手動で整理してください。公開済みで台帳登録が未完了のバンドルは
配布候補から除外し、問題として表示します。書き換えられたバンドルは自動修復しません。
台帳登録が完了した後の再試行は、元ファイル・登録先・ロード済みキャッシュが一致する場合のみ
既存のバンドルを返します。復旧はプロセス中断を対象とし、停電などによるデータの永続性は保証しません。
マテリアルは参照パスを書き換えるため、既存の同一ファイル用ソース変更記録は作成しません。

Assets 外の `.model`／`.mdl` は、標準マテリアルと GUID・パスを持つテクスチャ、および
埋め込みスケルトンに対応する外部 `.anim` クリップをまとめて
`Assets\Imported\ModelBundles` に取り込めます。埋め込みコピーは参照先と一致する必要があり、
同じテクスチャへの重複参照は共有します。クリップには GUID とパスが必要で、スケルトン GUID・
署名・トラック数を検証します。クリップ GUID の重複や既存アセット・キャッシュとの競合は拒否します。
モデル・外部マテリアル・テクスチャ・クリップを一括登録し、
既存の GUID・ファイルを上書きしません。使用済み GUID は再取り込み時も拒否します。
準備中のデータは `Config\ModelImportPending` に残し、公開後に台帳登録が失敗した場合は
未完了マーカー付きのバンドルを配布候補から除外します。準備完了後のプロセス中断は、
同じ元モデルを再度取り込むと復旧を試みます。元モデル・外部マテリアル・テクスチャ・クリップとコピーの
SHA-256、ファイル構成、GUID 競合を検証し、変更や競合があれば復旧せず保持します。
準備未完了のディレクトリと旧形式の復旧マーカーは自動復旧・削除しないため、ログと台帳を
確認して手動で整理してください。停電などによるデータの永続性は保証しません。
Terrain マテリアル・シェーダーを含む依存コピー、パスまたは GUID のないテクスチャやクリップ、
既存 GUID の再利用、FBX 等の形式はこの一括取り込みでは未対応です。
外部モデル・マテリアルの取り込み中は元ファイルの書き込みと削除を防ぎ、未対応の外部 Terrain
テクスチャ参照は実行時キャッシュへの登録前に拒否します。
閉じているモデル・マテリアルの GUID も検査します。Assets 内に検査できない対象ファイルや
リンクがある場合は、安全を優先して取り込みを拒否します。
失敗時にコピーが残ることがあります。コピー元の記録に失敗した場合もアセットは維持します。
これらの取り込み操作で設定した Model Renderer は、Scene/Prefab にモデルとマテリアルの
ID を保存して台帳から解決します。旧形式のパス参照は自動移行しません。
Model Renderer payload version 3 を保存し、従来の version 2 も読み込めます。
version 3 を含む Scene/Prefab は旧バージョンのエンジンでは読み込めません。
安全な移動操作はまだ提供していません。他のパス参照やロード済みキャッシュを壊す可能性があるため、
取り込んだファイルを移動・改名しないでください。
ロード済みの管理マテリアルを新しい登録先で読み込む場合、元と同じファイル ID・内容を確認できれば
未保存の編集を維持します。確認できない場合は編集を維持したまま読み込みを拒否します。保存後は
ファイルの同一性記録が無効になるため、この方法では移動後の再読み込みを自動解決できません。
既存の **Open Model...** は従来どおりのパス参照で、取り込みは行いません。

テクスチャの移動追従には、まだ対応していません。
マテリアルの **Select...** で Assets 外のテクスチャを選ぶと `Assets\Imported\Textures` に
上書きせずコピーし、Assets 内のファイルはそのまま参照します。選択したテクスチャの ID は
台帳にも登録され、外部からコピーした場合は元ファイルのローカル記録も試みます。
既存の実行時 GUID と台帳が競合する場合は割り当てを拒否します。失敗時も台帳の登録が残ることがあります。
マテリアルは引き続きパスも使用するため、ID の登録だけでは移動・改名に追従しません。
画像データを検証し、無効または割り当てに失敗した
場合は元の設定を維持します。失敗時にコピーが残ることがあります。
テクスチャ参照パスは Material version 5 と Model version 6 で UTF-8 保存します。
旧 Material version 4 と Model version 3～5 は従来のネイティブ文字コードで読み込みます。
旧形式を非 ASCII パスで読み込む場合は、保存時と互換性のある文字コード環境が必要です。
新形式で保存したファイルは、旧バージョンのエンジンでは読み込めません。

旧形式の Scene/Prefab はそのまま読み込めます。直接入力したパスと既存の参照は自動移行しません。
Inspector の **Import current** または **Browse...** で明示的に取り込み、Scene/Prefab を保存して
移行してください。管理済みのパスを直接編集すると ID 参照は解除され、通常のパス参照になります。

**Move / Rename...** は登録済みの UI 画像・WAV を Assets 内で移動します。管理台帳と ID は維持され、
対応済みの UI 画像・WAV の Scene/Prefab 参照は移動後のファイルを参照します。ただし同じファイルを
マテリアルや他の未対応参照でも使っている場合、それらは追従しないため移動しないでください。
既存ファイルは上書きしません。台帳 API は、両方の名前が同じファイルを指す場合に限り
大文字・小文字のみの改名に対応します。ダイアログでの操作は未検証です。それ以外の移動は
同一ボリュームでハードリンクを作成できるファイルシステムが必要です。
台帳更新に失敗した場合は、元ファイルと作成したリンクが同一実体であることを確認してから
未登録のリンクを削除します。中断時や確認・削除の失敗時、更新後の旧リンク削除に失敗した場合は
追加リンクが残ることがあります。ログを確認し、
両方の内容と台帳を確認してから不要なリンクを手動で削除してください。エクスプローラー等での直接移動は
追跡しません。複数プロセスで台帳を書き換えた場合、他の実行中プロセスの参照は自動更新されないため、
同じプロジェクトを同時に編集しないでください。

**Window > Asset References** は、開いている Scene と `Assets` 以下に保存された
`.scene` / `.prefab` 内の UI 画像・WAV・Model Renderer のモデル／マテリアルと
State Machine アセット、Terrain のレイヤーテクスチャと植生モデルの参照元、
オブジェクト ID、欠損を表示します。保存済みモデル内のマテリアル・アニメーションクリップのパス、
モデル内とマテリアル内の基本テクスチャパス、および Terrain マテリアルの各レイヤーの
テクスチャパスも検査します。
保存済み `.statemachine` の Enter/Exit アクションにあるアニメーションクリップ参照も検査します。
登録済みクリップは GUID を優先し、それ以外は保存パスを使用します。Custom アクション内の
独自データやコードが動的に読み込む参照は検査しません。
State Machine とクリップは参照先ファイルの存在を検査しますが、参照先の内容や GUID の一致までは
保証しません。
テクスチャの GUID は旧形式では台帳 ID とは限らないため、これらは保存されたパスを検査します。
パスのない GUID のみの通常・Terrain テクスチャ参照や、台帳にない GUID のみの
外部アニメーション参照は未解決として通知します。Terrain コンポーネントの GUID のみの
テクスチャ参照は未解決の参照として ID を表示します。
閉じたファイルは実行・インスタンス化せず読み取り、非アクティブなオブジェクトや Prefab の子も対象です。
編集中の Scene は未保存の内容を優先し、対応する保存ファイルは重複表示しません。Play 中は
実行中の Scene と保存ファイルを別々に表示します。Assets 外の Scene/Prefab と他の参照種別は対象外です。
シンボリックリンクやリパースポイントはたどらず、FlatBuffers 構造や対象コンポーネントの設定が不正なファイル、
未対応・読み取り不能なファイル、走査エラー、256 MiB を超えるファイルは一覧とログにエラーとして
表示します。他のコンポーネントの設定や Scene 全体の妥当性は検証しません。
エラーがある場合は解析結果が不完全です。
パネルを閉じていても、走査終了から15秒後に次の検査を開始します。メニューバーの
**Assets: ... missing/unresolved, ... scan issues** に欠損・未解決参照数と解析エラー数を表示し、クリックすると
詳細を開けます。**Refresh** で即時に再検査できます。開いている Scene の参照はフレーム境界で
コピーし、保存済みファイルの走査と参照解決は別スレッドで行います。
表示は検査時点のスナップショットであり、検査中やファイル変更直後には古い場合があります。
走査失敗時は前回の結果を維持して失敗を表示します。エディターの終了時は実行中の走査を待ちます。

動的ロードするファイルは、任意の `Assets\DynamicAssets.txt` に記載すると、上記の参照検査と
配布候補の検査に追加できます。UTF-8（BOM は任意）、1 行につき作業ディレクトリ基準の
`Assets\...` パスを 1 件記載します。空行と先頭が `#` の行は無視します。パスの前後の空白は削除せず、
絶対パス、`..`、不正な文字を含むパスや 1 MiB を超える一覧はエラーとして表示します。
存在しないファイルは参照検査と配布候補の検査で通知し、既知の一時ファイルや未完了の
マテリアル・モデルバンドルへの参照は配布候補の検査で通知します。
この一覧は手動で管理し、GUID による指定や未記載の動的ロードの自動発見はできません。一覧がなくても
検査は実行されますが、動的ロードの完全性は保証されません。

**Window > Asset Distribution** の **Refresh** は、保存済み Scene/Prefab の既知の参照を
確認しながら `Assets` 内の通常ファイルを配布候補として広く一覧化します。未使用ファイルや機密情報も
候補に含まれるため、共有前に内容を必ず確認してください。`Assets\AssetRegistry.assetdb` や
コンパイル済みシェーダーも候補です。既知の一時ファイルである
`Assets\AssetRegistry.assetdb.lock`、`Assets\Shaders\.cache` 以下、
`Assets\Shaders\Compiled\.build` 以下は別一覧に表示し、候補から除外します。
それ以外の未知ファイルは `.tmp` 等の名前でも除外しません。
**Copy candidate paths** は候補のプロジェクト相対パスをクリップボードにコピーします。

UI画像・WAV・Model Renderer の欠損 ID／ファイル、モデル・マテリアルの既知の欠損パス、
Assets 外や既知の一時ファイルへの参照、
不正な台帳・Scene/Prefab、読み取り／走査エラー、シンボリックリンクやリパースポイントは問題として表示します。
保存されていない編集内容は対象外です。未対応のモデル内部参照や他のコンポーネント、一覧にない動的ロード、
Assets 外のファイル、実行ファイルや DLL は網羅していないため、問題がなくても一覧の完全性や
配布可能性は保証されません。Refresh は同期的に走査するため、大きなプロジェクトでは
エディターが待機します。ファイルを変更した後は再度 Refresh してください。
ファイルのコピーや配布パッケージの作成は行いません。再インポート操作も未実装です。

実行時は Assets を含むディレクトリを作業ディレクトリにし、配布時には参照するファイルと
`Assets\AssetRegistry.assetdb` を手動で含めてください。`AssetRegistry.assetdb.lock` は
排他制御用の一時ファイルであり配布不要です。現在 `.gitignore` は取り込んだファイルと台帳を
除外するため、別PCへ渡す際は明示的なコピーが必要です。

mono クリップで **3D Spatial** を有効にし、アクティブ／persistent Scene 全体で有効な
**Audio Listener** をちょうど1つ追加します (通常はカメラ上)。Listener のローカル +Z/+Y が
forward/up を定義します。X3DAudio がスピーカーの定位と doppler を適用します。
Min/Max Distance は減衰と最大距離を超えた場合の無音化を制御します。Listener がない場合、
spatial voice は明示的にログへ記録されてミュートされます。複数ある場合は最初の Listener を使い、
設定エラーをログに記録します。

既定の XAudio2 出力デバイスは初回再生時に開きます。`--help`、Scene の読み込み、無音の
エディター操作では開きません。出力／voice の失敗はログに記録されます。デバイスコールバックは、
無音のキュー済み voice を無期限に残さず、影響を受けたゲームプレイのミキシングを停止します。
その後に明示的に再生すると出力を再度開けます。
ゲームコードから `AudioSourceComponent::play`、`pause`、`stop`、`isPlaying` を使用できます。
`isPlaying` は一時停止中も含め、バッファがキューに残っていることを示します。
`AudioSystem::playbackSeconds` はループ再生分を含む、消費済みサンプル時間を返します。
クリップ、Loop、Spatial モードを変更すると voice を停止します。再開するには play を呼び出してください。

編集中に voice が再生されることはありません。Play On Awake はランタイムコンポーネントの有効化時に
再生を開始します。Pause はすべてのミキシングを停止し、サンプルカーソルを保持します。
Step で source が初期化されることはありますが、一時停止中にオーディオが進むことはありません。
Resume で再生を続行します。Stop、コンポーネントの無効化／削除、shutdown では voice を破棄します。
Play の複製は不変のキャッシュ済み WAV データを共有しますが、可変 voice は共有しません。

# GPU オクルージョンカリング

Renderer Statistics の **GPU Occlusion Culling** を有効にすると、同じフレーム内の
Hi-Z 可視判定と count buffer による `ExecuteIndirect` を Opaque/AlphaTest のカラー描画に適用します。
既存の depth pre-pass と shadow pass は、引き続き投入済みジオメトリをすべて描画します。
Transparent 描画は従来どおり直接実行され、順序も維持されます。

標準 Z の depth target を R32_FLOAT としてサンプリングします。2のべき乗に拡張した
R32_FLOAT mip chain には、未描画ピクセルの深度1を含む**最大深度**を格納します。
安全な bounds を持つ各 instance は GPU 上で world AABB を投影し、画面矩形を2 pixel 拡張して、
最も近い深度をカメラ方向へ bias します。instance を除外するには、選択した mip で矩形と重なる
すべての Hi-Z cell がその矩形より手前にある必要があります。未検証のアニメーション bounds、
退化した bounds、有限でない投影、near plane との交差は可視のままです。
過去の depth を保持する `CameraClearMode::Nothing` ではカリングを無効にします。

共有 draw batch 内でも instance ごとに判定します。可視 instance の128-byte 定数データを、
その batch 用に予約された範囲へ詰め直します。各 batch には `D3D12_DRAW_INDEXED_ARGUMENTS` と
32-bit command count からなる24-byte packet を設定します。空の batch は count 0 となり、
predicate 付き Draw や instance 数0の Draw を行うのではなく、カラー Draw 自体を実行しません。
候補 batch ごとの CPU state 設定と `ExecuteIndirect` の送信は引き続き発生します。
これは CPU 側で Scene をフィルターする方式でも、複数マテリアルをまとめた単一の indirect submission
でもありません。CPU object 準備、depth、shadow のコストは残ります。

Shader Visible Descriptor Heap は Renderer が CBV/SRV/UAV 用16,384 slot、Sampler 用2,048 slotを
共有管理します。TextureManager、PostProcess、GPU Occlusion、ImGui は同じ Resource Heap を使います。
解放された shader-visible slot は Direct Queue Fence の完了後まで再利用せず、割当時に完了済み slot を回収します。
PostProcess は線形Clamp/Point Clamp Samplerを共有 Sampler Heapへ登録し、
samplerDescriptorIndex/pointSamplerDescriptorIndexで直接参照します。PostProcess のRoot Signatureは
static samplerを使いません。RTV/DSV Heapはshader-visibleではないため別管理です。
SSSR環境Cubemapの回転Computeパスは、入力Cubemapとmip出力UAVを共有Resource Heapのdescriptor index、
Clamp Samplerを共有Sampler Heapから直接参照します。Descriptor Tableは使いません。
Particleの通常・GPU・ソート描画も共有Sampler HeapのparticleSamplerDescriptorIndexを使い、
Particle用Root Signatureはstatic samplerを使いません。
Model/DeferredのIBLテクスチャはLightingConstantsのiblTextureDescriptorIndicesで共有Resource Heapを直接参照し、
サンプラーはiblSamplerDescriptorIndexで共有Sampler Heapを参照します。
ModelのBaseColor/Normal/MetalRough/AO/EmissiveおよびTerrain layer SRVはroot constantsで渡す
descriptor indexから共有Resource Heapを直接参照します。
Model material texture samplingはmaterialSamplerDescriptorIndexのlinear-wrap samplerを使います。
Model/Deferredのshadow comparisonもshadowSamplerDescriptorIndexで共有Sampler Heapを参照し、
shadow map SRVはshadowTextureDescriptorIndexで共有Resource Heapを直接参照します。
DeferredのG-Buffer/depth/CACAO SRVとcompute出力UAVはroot constantsで渡すdescriptor indexから
共有Resource Heapを直接参照し、反射SRVもdispatchごとのroot constantsから直接参照します。
Deferred computeにDescriptor Tableはありません。
Model/DeferredのRoot Signatureにstatic samplerはありません。
PostProcess の Tone Mapping、組み込みエフェクト、Bloom/Auto Exposure/Light Shafts compute、Light Shafts fallback、
最終出力、ユーザー定義パス、OCIO パスは Root Signature 1.1 の直接 Indexing を有効にし、
入力・副入力・第3入力とACES 2 LUTを共有 Resource HeapのDescriptor Indexから直接参照します。
Tone Mappingと最終出力では、自動露出の2D履歴とACES 2の1D LUTを別々のDescriptor Indexで参照します。
PostProcessグラフィックスRoot SignatureにDescriptor Tableはありません。旧t0/t1/t2宣言を使うカスタムShaderは
`PostProcess.hlsli` の直接Indexing helperへ移行してください。OCIO LUTのdescriptor indexは38個のResource indexと
38個のSampler indexを持つroot SRVから読みます。Bloom/Auto Exposure/Light Shafts computeの出力UAVも
b3でdescriptor indexを受け取り、共有Resource Heapから直接参照します。

リソースと descriptor はフレーム単位で管理し、fence 完了後にのみ再利用します。
Hi-Z生成のdepth／前mip SRVと出力UAVはroot constantsで渡すdescriptor indexから共有Resource Heapを
直接参照します。Hi-Z生成PipelineにはDescriptor Tableがありません。mip の遷移では書き込み先を
更新する間もソース mip を読み取り可能な状態に保ちます。
Occlusion判定もHi-Z SRVをroot constants経由で直接Indexingします。
カラー command list の実行前に、生成した instance を shader-read 状態へ、packet を
indirect-argument 状態へ遷移させます。CPU readback は非同期の統計取得だけに使い、
現在フレームの可視判定には使いません。詰め直しは連続する64-instance tile をまたぐ
group-wide prefix scan で、ソート済みキューの順序を維持します。wave size や atomic の実行順には
依存しません。これにより、実運用の `EQUAL` depth 比較を含め、同一平面上で重なる instance の
カラー描画順を保持します。

カメラカリングでは、jitter と変換済みカメラを含む透視／正射影に対して、
`CameraFrustum` のワールド空間 clip plane を使います。
`CameraComponent::getFrustum`、`RenderView::frustum`、`DX12Renderer::setFrustum`、
`RenderQueue::submit` は `DirectX::BoundingFrustum` の代わりにこの型を使います。
構築には `CameraUtils::buildWorldFrustum` を使用してください。従来の数学用 `Frustum` alias は、
透視射影専用の DirectX collision query 向けに引き続き利用できます。
カメラ行列が無効な場合はエラーを記録し、clip-plane カリングを無効にします。

Depth clear、model pass、Hi-Z、overlay は `CameraUtils::toPixelViewport` を共有します。
この変換は浮動小数点の丸めがあっても、正規化 viewport の端を render target 内に収めます。
Model の scissor rectangle は clear と同じ floor/ceil 規約を使います。
カリング入力の検証では、右端／下端に対する小さな浮動小数点丸め超過のみを許容します。
範囲外または有限でない入力は明示的に失敗させます。

統計は直接送信、indirect 送信、完了した GPU color draw を区別します。
**CPU-visible Objects + GPU Terrain Candidates** は CPU 可視モデルと GPU 地形候補の数であり、
GPU frustum／オクルージョン判定の統計ではありません。
**Occluded Color Instances** は一意な GameObject 数ではなく、submesh instance 数を数えます。
完了済み slot の統計は現在フレームより遅れることがあり、その slot でカリングが無効なら0を返します。
カリング有効／無効時の GPU frame time を比較してください。小規模な Scene では Hi-Z の構築と
詰め直しのコストが削減分を上回る場合があります。

## 現在のポーズに基づくアニメーション境界

アニメーションモデルでは、bounds 判定と GPU 描画に同じ不変の
`SkinningPaletteSnapshot` を使います。前フレームのポーズ、クリップ全体の推定値、
bind-pose bounds 周辺の固定 padding で可視性を決めることはありません。
GPU mesh 作成時に、各 bone の影響を受けるローカル位置の最小／最大値と rigid vertex を
キャッシュします。weight が非負なら、shader の正規化線形ブレンドは、これらの影響範囲を
変換した領域の和集合内に収まります。各フレームでは bone matrix の後に、正確な
mesh-node/world matrix を適用して範囲の各頂点を変換します。これにより mesh 全体を CPU skinning
せずに、Model 空間の skinned mesh、mesh-local vertex、ブレンド済みポーズ、非一様／負の scale、
weight のない vertex に対応します。

Bounds の演算には double 精度を使い、桁落ちと正規化を含む値の大きさに応じた float 誤差 margin と、
外側へ丸めた extent を適用します。shader の weight しきい値に近い vertex は rigid と skinned
両方の範囲に含めます。Bone index は shader と同じく255で clamp し、未使用 palette slot も
GPU 描画と同じ単位行列の動作を維持します。Animator の bind-pose 補正逆行列は affine 行列の
最終列 `(0, 0, 0, 1)` を厳密に保持します。汎用の行列逆変換では同次成分が1から丸められる場合が
あるためです。Clip と Controller の初期化は有限でない、特異、または affine でない bind transform
を明示的に拒否します。Bounds 検証は厳密なままです。無効な palette の診断には最終列も含め、
許容誤差で失敗を隠したり描画時 palette を変更したりしません。

Renderer は現在の mesh bounds を統合して Model 全体の frustum 判定を行い、その後、各 mesh の
ポーズ bounds を frustum 判定、Transparent のソート、Opaque/AlphaTest の Hi-Z に使います。
画面外の shadow caster も引き続き shadow を送信します。Skinning の draw batching は変更せず、
アニメーション更新も停止しません。Scene/Prefab やアセット schema の移行は不要です。

無効な weight、利用できない影響範囲 cache、有限でない／射影行列、無効な palette 数、
float overflow の危険はログに記録され、アニメーション bounds カリングを無効にします。
`RenderItem::animationBoundsValid` の既定値は false です。そのため bind-pose bounds だけを
指定する呼び出し側では、従来どおり安全のためアニメーションカリングを迂回します。
Near plane と交差する場合も Hi-Z の可視扱いを維持します。

## スキニング結果の再利用

Bone Weight を含むメッシュは、フレーム内の同じ頂点バッファと姿勢パレットの組み合わせごとに
Compute Shader で一度スキニングし、深度・シャドウ・色・透明描画で結果を共有します。
現在と前回の位置、法線、接線、従法線を保持するため、モーションベクトルも従来の姿勢履歴を
使用します。Bone Weight のないメッシュは Compute 処理を行いません。アニメーションのない
モデルの bind pose も同じ仕組みで共有し、異なる姿勢や前回履歴は共有しません。

結果バッファは `COMMON` 状態で作成し、Compute 書き込み用に `UNORDERED_ACCESS`、
描画用に頂点バッファ状態へ遷移します。フレームスロットごとに保持し、GPU の完了後に再利用します。メッシュ数と
頂点数に応じた GPU メモリと Compute 実行のコストが増えるため、パス数の少ない場面での
高速化は保証されません。

# Terrain Phase 1/2/3/4/5/6/7: 生成、マテリアル、PhysX、チャンク、LOD、バックグラウンドビルド

Hierarchy のコンテキストメニューから **Create Terrain** を選択するか、既存の GameObject に
**Terrain** コンポーネントを追加します。新しいコンポーネントには平坦な 65x65 グリッドが
含まれます。Terrain レイヤーを明示的に有効にするまでは既定マテリアルを使い、既存の model
pipeline 経由でエディターと Play/Runtime の両方に描画されます。Model Renderer は不要です。

Terrain Inspector では次の項目を設定できます。

- **Size X / Size Z**: 原点を中心とするローカル空間での幅と奥行き。
- **Height Scale / Height Offset**: `localY = offset + sample * scale`。
- **UV Repeat X / Z**、**Cast Shadows**、地表の反射を受ける **Receive SSSR**。
- **Chunk Cells (16..1024)** と **Apply Chunk Settings**: 適用済みサーフェスを高さデータや
  mesh 寸法を変えずに再分割します。
- **Enable Terrain LOD**、**Maximum LOD (1..4)**、**LOD Distance**、**Apply LOD Settings**:
  距離に応じたチャンク簡略化を明示的に有効化します。
- **Apply / Rebuild**: サンプルを変えずに編集した寸法を適用します。
- **Import Heightmap...**: PNG、TIFF、BMP から高さデータを読み込み、編集済み寸法で再構築します。
  8/16-bit grayscale PNG の精度を保持します。
- **Create Flat**: 指定した X/Z サンプル数と一定の正規化値で高さを置き換えます。
  インポート済み高さデータも置き換えられます。
- **Generate Noise**: seed 付き Perlin noise または FBM で高さを置き換え、編集済み mesh 寸法を適用します。
  Compute Shader を使用し、正準高さを GPU 上に保持します。GPU backend が未初期化の場合は失敗します。
- **Background** の段階／時間と **Cancel Terrain Generation**: 生成とすべての Apply ボタンは
  作業をキューに入れ、完了結果が安全なフレーム境界で適用されるまで現在の Terrain を維持します。

Height sample は sRGB 色ではなく、`[0, 1]` の線形数値データです。インポートでは gamma
metadata を無視して red channel を取得し (alpha は無視)、画像の先頭行をローカル `-Z` に、
そこから `+Z` 方向へ増加するよう対応付けます。各 pixel が1頂点になります。画像を暗黙に
リサイズすることはありません。非正方形グリッドにも対応します。各軸の寸法は2..1025 samples、
物理サイズは0.01..100000、height scale は0..100000、height offset は-100000..100000、
UV repeat は0.001..10000 です。入力が無効な場合はログに記録して以前の Terrain を維持し、
Inspector 操作では状態メッセージも表示します。

Scene/Prefab payload には正規化サンプル、寸法、UV repeat、shadow flag、SSSR の受信設定を埋め込みます。
通常どおり保存してください。個別の model asset を保存する必要はなく、インポート後に元画像も
不要です。再読み込み、複製、Play clone では独立した生成ジオメトリを作成します。
Inspector で未適用の項目は保存されません。Transform、親 Transform、layer、コンポーネントの
有効／無効、frustum culling、既存 render path の occlusion 動作には標準エンジン機構を使います。

CPU API は `Source\Terrain\Data\Heightmap.h` と
`Source\Terrain\Geometry\TerrainMeshBuilder.h` にあります。データの適用には
`TerrainComponent::setTerrain` を使います。生成結果には32-bit index、+Y 向きの三角形、
面積で重み付けした平滑法線、正規直交の tangent frame、UV、mesh/model bounds が含まれます。
再構築時は以前の model handle を破棄します。キュー済みの不変 CPU snapshot と GPU fence により、
送信済みジオメトリは安全に保持されます。

Streaming は対象外です。Phase 8 では明示的に実行する CPU hydraulic erosion、Phase 9 では GPU noise、
Phase 10 では後述する静的植生配置を追加します。Phase 7 では Inspector の生成／インポート／Apply を
非同期化します。同期 C++ API と Scene/Prefab 読み込みは同期で実行されます。非同期処理が必要な場合は
`request*` API を使用してください。
いずれの API でも毎フレーム再生成しないでください。

## プロシージャル生成 (Phase 2)

Terrain Inspector で **Procedural Heightmap** を編集し、**Generate Noise** をクリックします。
生成は明示的な操作であり、コントロールのドラッグ中に連続実行されることはありません。
既存のインポート／平坦／生成済み高さを置き換えます。失敗時は診断情報と状態を表示し、
以前の Terrain と最後に正常適用された recipe を保持します。

| コントロール | 意味／対応する値 |
| --- | --- |
| Noise Mode | Perlin (1 octave) または FBM (Perlin octave の重み付き合成) |
| Seed | 0 と 4294967295 を含む、任意の unsigned 32-bit 値 |
| Noise Samples X / Z | 長方形グリッドを含む、各軸2..1025 samples |
| Frequency | グリッド全体の各軸に配置する基本 noise cell 数、0.001..1024 |
| Noise Offset X / Z | 基本 noise 空間での平行移動、-100000..100000 |
| Octaves | 1..12 (FBM のみ) |
| Persistence | 後続 octave の振幅倍率、0..1 (FBM のみ) |
| Lacunarity | 後続 octave の座標／周波数倍率、1..4 (FBM のみ) |

既定値は FBM、seed 0、65x65 samples、frequency 4、offset 0、6 octaves、
persistence 0.5、lacunarity 2 です。Perlin では FBM 専用コントロールを無効にしますが、
その設定値は保持します。どちらの mode でも、保存されるすべての field が有効でなければなりません。
既存の **Height Scale / Height Offset** は、生成した正規化サンプルを local Y に変換します。
Mesh の幅／奥行きは物理サイズに影響しますが、サンプリングする noise domain は変わりません。
解像度を変更しても、共通する座標での値は維持されます。

基本のサンプル座標は
`(x / (width - 1) * frequency + offsetX, z / (height - 1) * frequency + offsetZ)` です。
各 octave では同じ seed を維持し、両座標に lacunarity、振幅に persistence を乗算します。
Offset は octave のスケーリング前に適用します。負の座標は切り捨てではなく数学的 floor を使います。
Perlin noise は hash 化した格子座標、固定された8つの単位勾配、5次補間を使い、
変更可能な permutation table やグローバル乱数生成器には依存しません。
FBM は重み付き合計を octave 振幅の合計で除算します。符号付き noise は保守的な固定勾配上限を用い、
`0.5 + 0.5 / sqrt(2) * signedNoise` で変換します。出力は有限かつ `[0, 1]` ですが、
マップごとにこの範囲いっぱいまで引き伸ばしません。これにより、各グリッドの最小／最大値に応じて
Terrain のコントラストを変えるのではなく、隣接 domain 間で相対的な高さを保ちます。
FBM の octave が1つ、または persistence が0の場合、Perlin と完全に同じ結果になります。

最も高い octave 周波数に対して十分な sample 数を使ってください。サンプルが不足すると
細部が alias し、全サンプルが格子交点に一致すると一定値0.5のマップになります。
Generator が解像度、周波数、octave 数を黙って変更することはありません。
最大設定値は演算と割り当ての安全上限であり、毎フレーム、12 octaves で数百万頂点の Terrain を
生成する推奨値ではありません。バックグラウンド生成については後述の Phase 7 を参照してください。

`TerrainComponent::generateNoise` は GPU 高さと mesh を生成し、トランザクション方式で適用します。
CPU 高さが必要な場合は `getHeightSnapshot()`、保存には現在の描画世代の同期 snapshot を使います。
同じ GPU／driver／ビルド内では、生成順や他のエンジン乱数処理にかかわらず、
同じ recipe から同じ GPU サンプルが得られます。

現行 Terrain payload version 8 は、**最後に正常適用された noise recipe** を保存します。
Scene/Prefab/Play の複製では実際の高さサンプルと recipe の両方を保持します。
保存済みサンプルが正であり、読み込み時に暗黙の再生成は行いません。
画像のインポート、平坦グリッドの作成、寸法の再構築後も、現在の高さと一致しない場合を含め、
次回生成用に最後の noise recipe を保持します。Inspector で未適用の recipe 編集は保存されません。
現行 terrain payload version 8 のみを読み込みます。旧 version は拒否し、recipe が無効／欠落している場合も
既存 Terrain を置き換えずに拒否します。

## Terrain マテリアルレイヤー (Phase 3)

**Terrain Material Layers** を開き、**Enable Layered Material** を有効にして各レイヤーを編集し、
**Apply Terrain Material** をクリックします。適用するまでは編集値は下書きであり、
Scene/Prefab の保存には適用済みの値のみが含まれます。**Reset Layer Draft** は soil/grass/rock/snow
の各レイヤーを無効にした既定値へ戻しますが、サーフェスはただちに変更しません。
レイヤーを有効にするまでは、既存 Terrain は白色／既定マテリアルのままです。

不透明な PBR レイヤーを1..4個、順序付きで設定できます。Layer 0 は未適用領域を埋めます。
後続レイヤーは coverage に応じて、それまでの全レイヤーに重ねられます。

`coverage = strength * heightBand(sample) * slopeBand(localSlopeDegrees)`

最小／最大の範囲内では band は1です。範囲外では設定した blend width にわたって smoothstep で
0まで滑らかに減衰します。幅が0の場合は境界を含む段差になります。重ねるレイヤーは以前の weight に
`1 - coverage` を乗じ、自身の weight に `coverage` を受け取ります。範囲に隙間や重なりがあっても、
weight は非負で合計1になります。coverage が1の高位レイヤーが全面を覆います。
一部だけ重ねるには strength を下げます。Base layer は残り全域を埋めるため、範囲と strength は使いません。

- **Height** は元の正規化 heightmap sample であり、ワールド Y やマップごとの最小／最大値への
  再マッピングではありません。Height offset/scale を変えても、この正規化値による band 判定は変わりません。
- **Slope** は生成した平滑頂点法線と local +Y の角度 (度単位) です。物理寸法／height scale の変更時に
  再計算します。Object／親の変換は完成したサーフェスを移動しますが、ローカルでの自動レイヤー判定は変えません。
- Coverage は heightmap の各頂点で計算し、三角形内で補間します。テクスチャと PBR 値は pixel 単位で
  ブレンドされます。狭い遷移には十分な heightmap 解像度を使用してください。Splatmap やブラシ塗りには対応しません。

各レイヤーには、線形 RGB tint、metallic／roughness factor `[0,1]`、normal scale `[0,2]`、
UV repeat `[0.001,10000]`、任意の **BaseColor**、**Normal**、**Metallic-Roughness**
テクスチャを設定できます。Layer UV repeat は terrain mesh の UV Repeat X/Z に乗算され、
サンプリングは wrap します。BaseColor は sRGB からデコードし、Normal と Metallic-Roughness は
線形データとして扱います。Metallic には青チャンネル、roughness には緑チャンネルを使い、
それぞれのレイヤー factor を乗算します。テクスチャがない場合は白の BaseColor、
平坦な tangent-space normal、中立の白 MR を使うため、スカラー factor はテクスチャなしでも機能します。
テクスチャ読み込みに失敗した場合は警告を記録し、標準マテリアルと同じ既定値を使います。
Terrain layer は不透明であり、BaseColor alpha は使用しません。Normal vector は共通の tangent frame
でブレンドして再正規化し、terrain の object transform に従います。

Height interval は `[0,1]`、slope interval は `[0,90]` の順序付き範囲とします。
Height blend width は `[0,1]`、slope blend width は `[0,90]`、strength は `[0,1]` です。
無効なレイヤーを含め、保存されるすべての slot は有効かつ有限でなければなりません。
テクスチャ参照には GUID と path hint を使います。テクスチャを選ぶと参照が下書きに設定され、
**Clear** は削除を下書きに反映します。テクスチャは外部アセットのままなので、利用可能な状態を保ってください。
Component の hint は既存の component 永続化方式 (解決済みパス) に従います。
単体／埋め込み material asset の hint は、それを所有するファイルからの相対パスです。

`TerrainComponent::setMaterialSettings` は設定をトランザクション方式で適用し、
`getMaterialSettings` は適用済み設定を返します。再構築／インポート／noise 生成では適用済み
サーフェスを維持し、blend weight を再計算します。Material は MaterialManager が共有する不変 CPU asset であり、
新しい MaterialComponent ではありません。各 Terrain は生成した model/material handle を所有します。
Scene/Prefab/Play の複製は独立した handle を持ちますが、テクスチャ参照は共有します。
キュー済みの不変なジオメトリ／マテリアル snapshot と GPU fence は、再生成や component 破棄後も、
最初の GPU upload 前を含めて有効です。Forward と Deferred は同じサーフェスサンプリング処理を使います。

標準 Material は **Base Color**、**Metallic**、**Roughness**、**Specular** を持ち、いずれも
`[0,1]` の値です。Specular の既定値 `0.5` は非金属の F0 `0.04` に対応し、
Metallic が1の場合は Base Color が F0 になります。Material の Specular は既定値 `0.5` で、Terrain レイヤーの PBR 設定は Metallic／Roughness を使います。

Terrain component version 8、Material asset version 4～5、Model asset version 3～6 を読み込みます。
それ以外の version の payload／asset は拒否します。標準マテリアルの property layout は64 bytesを維持し、
Specular の override を追加します。

## サーフェスクエリと PhysX 衝突判定 (Phase 4)

**Terrain** と同じ GameObject の **Add Component** から **TerrainCollider** を追加します。
このコンポーネントは任意であり、サーフェスクエリや描画に必要ではありません。
既存の PhysX mesh backend を使い、生成済み三角形をメモリ内で cook します。
外部 `.physics` ファイルは不要です。Scene/Prefab/Play の複製は共通の collider 設定を保持し、
有効化時に埋め込み済み terrain sample から衝突形状を再生成します。

- Terrain Collider は **static** かつ non-trigger であり、同じ GameObject に **Rigidbody** を
  追加できません。エンジン標準の TRS 階層でサポートされる親変換を含め、正の非ゼロ world scale と
  回転に対応します。反転、ゼロ scale、shear を含む衝突変換には対応せず、エラーを記録します。
  衝突を有効にする前に、対応している変換を適用してください。
- 共通の collider friction/restitution、layer、collision mask、query filter、Rigidbody collision event は
  既存の physics 経路を使います。**Center** は collider のみに適用される任意の local offset です。
  物理形状を描画サーフェスと高さクエリ API に一致させるには0のままにしてください。
- インポート、noise 生成、Apply/Rebuild はジオメトリと同時に有効な衝突形状を更新します。
  cook/backend 更新に失敗した場合、以前の Terrain を保持します。同期 C++ 再構築は physics simulation
  の各 step の間に実行してください。Phase 7 の Inspector 要求はバックグラウンドで cook し、
  frame barrier で適用します。毎フレーム再構築しないでください。Object transform の変更は他の
  static collider と同様、次の physics simulation step で同期されます。
- Collider の有効状態は Terrain の表示状態と独立しています。Collider の無効化／削除、
  または object の非アクティブ化で physics shape を取り除きます。Terrain を削除すると衝突形状も
  切り離され、Terrain を再追加すると次の fixed update で再接続されます。
- 既存の **CharacterController** による移動は terrain triangle と衝突し、slope/step 設定を使って
  接地状態を報告します。Controller 自体は重力や高さへの吸着を追加しません。
  ゲーム側で `move` に下向きの移動を与えるか、後述の任意の移動コンポーネントを使用してください。
  再生成時は controller がキャッシュした三角形を無効化しますが、地面が上昇しても body を瞬間移動させません。
- 基本的なプレイヤーキャラクターを作るには、Player GameObject に **CharacterController** と
  **Character Controller Movement** を追加し、アクティブな **Main Camera** を Player の子にします。
  移動コンポーネントは fixed update 中に WASD を読み取り、ワールド X/Z 方向へ毎秒5 unit 移動し、
  移動方向へ滑らかに向きを変えながら重力を適用します。右マウスボタンを押しながらマウスを動かすと
  三人称カメラを回転できます。カメラは Player の後方で一定距離を保ち、collider に対して
  sphere cast を行い、めり込みを避けます。プレイ中は **Game** view にフォーカスしてください。
  Player に **Rigidbody** を追加しないでください。CharacterController はすでに PhysX actor を所有しており、
  エンジンは同一 object 上での併用を拒否します。

公開 CPU API は PhysX に依存しません。

```cpp
const auto local = terrain->sampleLocalSurface(localX, localZ);
const auto world = terrain->sampleWorldSurface(worldPosition);
if (world)
{
    const float groundY = world->position.y;
    const Engine::Vector3 groundNormal = world->normal;
    // ゲームプレイでこのサーフェスを利用し、CharacterController の衝突処理を置き換えないでください。
}
```

`TerrainSurface` は位置と、平滑化した描画法線ではなく**幾何学的な面法線**を保持します。
Local XZ のクエリ範囲にはグリッド境界を含みます。高さは双線形補間ではなく、
実際の `a,c,b; b,c,d` mesh triangle に一致します。World query は入力 Y を無視し、
world XZ における**最も高い**垂直交点と上向き法線を返します。逆変換可能な affine transform に対応し、
メモリ割り当てを行わないグリッド走査を使います。投影された Terrain の範囲外では
`std::nullopt` を返します。共有 edge では隣接するどちらかの面法線が使われる場合があります。
無効／有限でない query 入力はログに記録します。Query は最新の完了済み CPU snapshot とその mesh 設定を使い、
GPU 地形更新後は旧世代を返す場合があります。初回 snapshot が未完成なら `std::nullopt` です。
現在の描画世代の snapshot は要求時に非同期取得します。
Collider Center、有効状態、filter とは独立しています。

## 常駐チャンク管理 (Phase 5)

Terrain は **1つの GameObject、不変の正準 GPU 高さ、要求時の CPU snapshot／互換 model**で構成されます。
互換 Model はチャンクごとに1つの mesh を含みます。TerrainCollider は同じ actor 上に、
各チャンクに対応する static PhysX triangle shape を1つずつ作成します。
Query と collision event は非表示の子 object ではなく、元の TerrainCollider／GameObject を識別します。

**Chunk Cells (16..1024)** を設定して **Apply Chunk Settings** をクリックします。
新規 Terrain の既定値は **各辺64 cells** (1チャンクあたり最大65x65 vertices) です。
257x257 heightmap は4x4チャンクになります。Cell 数は sample 数やワールドサイズではありません。
対応範囲内の任意の整数を指定でき、2のべき乗である必要はありません。+X/+Z 側の端数チャンクは
残りの全 cell を保持します。チャンクの一辺がグリッドより大きい場合は mesh を1つ作ります。
最大対応サイズの1025x1025 heightmap を cell 数16で分割すると、mesh／shape は最大4096個になります。
画像インポートの上限は変わりません。

**Apply Chunk Settings** を実行するまでは、チャンクサイズの編集は下書きです。
このボタンは適用済み Terrain の寸法を使い、未適用の Size/Height/UV 編集は使いません。
**Apply / Rebuild**、インポート、平坦化、noise 生成、マテリアル変更では適用済みチャンク設定を維持します。
全チャンクは常駐し、分割によって距離単位の読み込み／解放や部分的な高さ編集が追加されることはありません。
Phase 6 では任意の LOD と早期チャンクカリングを追加し、Phase 7 では Inspector の再構築を
バックグラウンドで行います。Terrain 全体の bounds は維持されます。

法線、tangent frame、自動レイヤー weight は**グリッド全体**から計算します。
GPU 地形は全チャンクで頂点を共有し、互換用 CPU モデルを要求した場合は境界頂点を複製します。
UV は Terrain 全体の座標を維持し、チャンクごとにテクスチャが繰り返し開始されることはありません。
各 cell は1つのチャンクだけに属し、三角形は重複しません。
LOD 0 と衝突形状は元の対角線を維持します。高さクエリは Terrain 全体の完了済み snapshot を使うため、
結果は分割サイズに依存しません。

レンダラー初期化後の地形構築では、独立した Compute キューで全グリッドの頂点、
三角形インデックス、平滑法線、tangent frame、自動レイヤー weight を生成します。
通常の Terrain component では頂点 snapshot を生成・readback せず、CPU 描画モデルも保持しません。
GPU が分割座標、bounds、LOD range と全体 grid 向け index を生成します。
通常 build は Noise／Flat → mesh → chunk bounds／LOD index を**同じ Compute Command List の1回の提出**に連結し、
mesh 完了時の CPU fence 待機や readback を挟みません。GPU の UAV→SRV transition で後続段階へ渡します。
index buffer サイズは chunk の寸法と LOD 設定から事前に算出し、metadata と index の生成を
同じ compute submission に記録します。metadata の CPU readback を待ってから index を生成する必要はありません。
shader は chunk 座標、有限な bounds、LOD range、index 容量と総数を GPU で検証し、
無効な chunk の index を書き込みません。4-byte の検証 status だけを読み戻し、
異常時はログに記録して旧地形を保持します。
背景生成は最終 status の準備を非ブロッキング確認し、明示的な CPU fence 待機を行いません。通常 build の全体 bounds は
mesh 設定の X/Z 範囲と正規化高さ `[0,1]` から保守的に構成し、CPU 高さの走査も readback も不要です。
実際の chunk bounds は GPU 頂点から計算します。明示的な CPU 互換 model は従来の正確な全体 bounds を持ちます。
描画はその GPU index buffer を直接参照し、CPU による描画用 index 変換・upload は行いません。
描画・GPU LOD 選択の chunk 数は構築時に算出した GPU metadata の件数を使い、CPU 互換モデル用の chunk 別 index view を
必要としません。
生成時の chunk metadata も不変 GPU resource として保持し、次の worker build と共有して書き換えません。
通常の component build は metadata と chunk/LOD index を読み戻しません。
`getChunks()` または `getLodSnapshot()` の初回呼び出し時に metadata を同期 readback・検証して
両方の CPU 互換情報をキャッシュし、再生成時に破棄します。失敗時はログを出し、空または null を返します。
PhysX は高さと設定から必要なフル解像度の位置・三角形を一時生成して cook します。
GPU Terrain component は描画世代を適用後、保持した GPU 高さから物理用 snapshot をワーカーで
readback・cook し、frame barrier で衝突を更新します。物理の準備を待って描画を適用する必要はありません。
それまでは旧衝突が有効で、初回 snapshot が未完成なら衝突はありません。
`getModel()` が呼ばれた場合のみ別の GPU 生成で64 bytes/vertex の snapshot と全 chunk/LOD index を
同期 readback して互換 CPU モデルを作り、次の地形更新まで保持します。呼び出しには待機とメモリが必要です。
通常の build は GPU-only です。CPU model が必要な場合は `getModel()` を明示的に呼び出してください。
通常 build 結果の未使用な bounds-only CPU model は廃止し、全体 bounds は `TerrainGpuMeshData::localBounds` に保持します。
GPU Terrain は通常モデルの GPU cache を経由せず直接描画します。未使用の CPU model＋GPU Terrain buffer 併用経路と
専用のチャンク別 index buffer view は廃止し、描画には全体の `chunkDrawIndexBufferView` と GPU metadata を使用します。
明示的な CPU 互換モデルは通常モデルと同じ upload／fence 管理で描画できます。
CPU model の構築は明示的な互換 API に限定し、未使用の Sculpt・植生向け GPU 専用同期 wrapper と書き込みのみの計測項目も削除しました。
位置と UV の軸は CPU で準備します。Mesh shader は正規化 GPU 高さと現在の height scale／offset から
頂点 Y を計算するため、寸法・高さ変換・マテリアル・chunk／LOD の変更でも GPU 高さを再利用できます。
`TerrainGpuMesh::readHeightSnapshot()` は、保持した GPU 高さ世代から CPU snapshot を取得・検証する
同期 API です。CPU 高さ／PhysX の専用 snapshot task がワーカーから呼び出します。
通常の GPU Noise／Flat 生成と GPU 高さの再利用では、高さ readback と CPU 高さの常時保持を行いません。
生成時の CPU model／高さ snapshot 切替フラグは廃止しました。保存・物理・CPU API の専用境界でのみ読み戻します。
Terrain shader は `-denorm preserve` と高さ変換の `precise` 演算を使い、非正規化値による
CPU 再生成をなくします。検証で不一致を検出した場合はエラーとして旧地形を保持し、再生成しません。
急峻な境界やゼロ幅の傾斜ブレンドも GPU で計算し、描画と CPU snapshot は同じ weight を使います。
CPU 補正と、それに伴う CPU mesh upload への切替は廃止しました。GPU の計算結果を採用します。
Terrain の生成には初期化済み GPU backend が必要です。未初期化、提出・同期の失敗はログに記録し、
構築を中止して適用済み地形を保持します。検証 status の読み戻しは残るため、高速化は保証されません。
分割によって heightmap の上限が増えたり、out-of-core storage が使えるようになったりはしません。
GPU 分割変更は描画と衝突を別々に staging して置き換えます。描画 build／snapshot 提出の失敗は旧 Terrain を
維持し、snapshot readback／cook／backend の失敗は新しい描画を戻さず旧衝突を維持します。
キュー済み model/material snapshot は submission fence が完了するまで古いチャンクを保持します。
ジオメトリ変更時は Character Controller の cache を無効にします。Contact/trigger の計数は
shape pair ごとに追跡しつつ、body が隣り合う複数チャンクに接触した場合も GameObject 単位の
event stream を dispatch します。Collider の設定と有効状態は全 shape に適用されます。
Debug collider/AABB 描画と physics shape 統計にはすべてのチャンクが含まれます。

公開 API:

```cpp
if (terrain->setChunkSettings({ 32 }))
{
    for (const auto& chunk : terrain->getChunks())
    {
        // 行優先の列／行、sampleX/sampleZ、cellsX/cellsZ、meshIndex、bounds。
        // 位置と bounds は Terrain 全体のローカル空間です。
    }
}
```

`getChunkSettings()` は適用済み設定を返します。最初の生成前は `getChunks()` は空です。
成功した再生成後は span／参照が無効になります。`getModel()` は引き続き、
行優先のチャンク mesh を含む生成 Model 全体を返します。`TerrainCollider::getChunkAssets()` は
同じ順序で不変の cook 済み asset を公開します。旧 `getPhysicsAsset()` が返すのは**最初のチャンクのみ**です。
生成済み model handle を外部から unload しないでください。

### 物理用 snapshot と互換 API の世代

PhysX 三角形方式は維持します。HeightField や GPU 物理への変更は行いません。
`TerrainComponent::getRevision()` は適用済み地形、`TerrainColliderComponent::getSourceRevision()` は
現在の衝突 asset の世代です。`getRequestedRevision()` と `getSnapshotStatus()` は物理の追従状況を返します。
GPU 高さの readback は **8 bytes/sample** の1 payloadで、三角形 cook 用 CPU データは task 完了後に解放します。
この task は描画 mesh／topology を再生成しません。衝突が追いついていない間の PhysX raycast は旧衝突を返します。
初回は snapshot 適用後、次の collider activation／fixed update から PhysX shape が有効になります。

新しい地形で pending snapshot をキャンセルし、frame barrier でも世代を照合します。
無効化・破棄時も pending callback をキャンセルします。失敗時に無限再試行せず、Inspector の
**Refresh Collision Snapshot** または `requestSnapshot()` で明示的に再試行できます。
Inspector には衝突／要求世代、snapshot 状態、readback bytes／payload 数を表示します。

`getHeightSnapshot()` は要求時の**適用済み描画 revision**を非同期取得し、最新の完了済み CPU snapshot を返します。
取得中は旧 snapshot を維持し、初回未準備なら null です。Heightmap／mesh 設定／revision は一体で保持し、
現在の描画設定と旧 CPU 高さを混ぜません。`sampleLocalSurface()`／`sampleWorldSurface()` もこの契約を使います。
`getHeightmap()` は nullable な `const Heightmap*` に変更しました。ポインターは snapshot 更新時に失効するため、
保持・世代確認には `getHeightSnapshot()` を使用してください。
Inspector の **Terrain revision / CPU snapshot revision** と **CPU height snapshot** で追従状態を確認できます。
失敗時は旧 snapshot を維持し、自動で無限再試行せず **Refresh CPU Height Snapshot**／`requestHeightSnapshot()` で再試行します。

保存は現在の適用済み描画 revision の CPU snapshot をワーカー完了まで待ちます。
Frame callback は pump せず、未適用の生成要求は保存しません。失敗時は保存も失敗します。
複製と `getModel()` も現在の CPU 高さを明示的に待ちます。Chunk／LOD 互換 API の同期 metadata cache は維持します。
GPU 高さ snapshot は **8 bytes/sample** の1 payloadで、CPU 高さ・物理・描画の revision は独立です。
通常 Noise／Flat 描画 build はこの payload を発生させず、植生無効時の readback は topology status の **1 payload / 4 bytes** のみです。

Terrain payload version 8 は、埋め込み高さ、寸法、noise recipe、マテリアル設定、チャンク cell 数を
保存します。Scene/Prefab/Play は同じ分割を独立したジオメトリで復元し、cook 済み衝突形状を再生成します。
個別チャンクファイルや外部 physics ファイルは不要です。version 8 以外の payload と無効なチャンク設定は
拒否し、既存 Terrain を置き換えません。

## 距離 LOD とチャンクカリング (Phase 6)

LOD は現行 Terrain payload version 8 でも **既定で無効**です。version 8 以外の payload は拒否します。
**Enable Terrain LOD** をチェックし、下記の設定を編集してから **Apply LOD Settings** をクリックします。
適用には既存の適用済み heightmap、寸法、マテリアル、チャンク構成を使い、関係のない Inspector 下書きは
反映しません。再構築／インポート／noise／マテリアル／チャンク操作では、適用済み LOD 設定を維持します。

| コントロール | 意味 |
| --- | --- |
| Maximum LOD | 1..4。Level 0 はフル解像度、level N の内側は stride `2^N` |
| LOD Distance | 最初の切り替え距離 (world unit)、有限値0.1..1000000、既定値50 |

アクティブな各 render view は、各自のカメラ位置から、チャンク中心ではなく変換後の
チャンク AABB 上の**最も近い点**までの距離で LOD を選びます。親変換、回転、非一様 scale も考慮します。
距離が `D` 未満なら level 0、`[D,2D)` なら level 1、`[2D,4D)` なら level 2 とし、
利用可能な level と Maximum LOD の範囲に収めます。境界値ちょうどでは粗い level を選びます。
GPU 地形では Direct queue の compute pass が view ごとの距離判定と indirect draw 引数を生成し、
CPU は level を選択しません。GPU の color/depth は同じ FP32 入力・演算を使います。
幅／奥行きが小さい、または端数のチャンクでは利用可能な level が少ない場合があります。
候補 level は三角形数を確実に減らす場合のみ採用します。幅または奥行きが2 cells 以下のチャンクは level 0 のままです。

すべての level で同じフル解像度 vertex buffer と属性を再利用します。内側は間引いてサンプリングし、
フル解像度の外周とは三角形の transition strip で接続します。**元の単位幅の境界 edge はすべて保持**するため、
隣接チャンクが個別に選択した level でも、skirt、隣接 level に依存する stitching、
毎フレームの mesh 再構築なしで正確に接続できます。共有境界の高さ、法線、tangent、UV、
レイヤー weight は変わりません。簡略化で内側のサーフェスは変化し、距離境界で急に切り替わると
pop が生じることがあります。この段階では geomorphing、hysteresis、screen-error による選択は行いません。

GPU 地形は LOD が無効でも、CPU による地形全体／各チャンクの frustum 判定を行いません。
CPU は material、instance constants、RenderItem を**地形×pass 単位**で準備します。
GPU 地形の描画提出は CPU Model handle／snapshot や CPU LOD snapshot を必要としません。
GPU resource に地形全体 bounds と LOD 設定を保持し、描画後は対応する frame fence 完了まで
Renderer が resource を保持します。互換 Model は API 要求時のみ構築し、PhysX は高さから cook します。
不透明／alpha-test の color と depth が各1 item、影が有効なら各 cascade が1 item で、通常は最大5 item です。
各 pass の GPU 入力は208 bytes の world matrix、clip plane、カメラ／LOD 設定だけです。
チャンクごとの bounds／LOD range の再計算・毎フレーム upload や可視数の同期 readback はありません。
GPU が常駐 metadata から world AABB を計算し、frustum 判定、LOD 選択、可視 command の圧縮と counter 生成を行います。
各 pass は count buffer 付き `ExecuteIndirect` 1回で可視チャンクだけを描きます。最大 command 容量は
20 bytes×全候補チャンク数（16-byte 境界に切上げ）、counter は16 bytes/pass です。
FP32 の変換・plane 比較には入力の大きさに応じた保守的 margin を使い、境界付近は余分に残す場合があります。
明示的な CPU 互換 Model を別途提出する場合、汎用 Model Renderer の CPU カリング／LOD 選択を使います。
TerrainComponent の通常描画は常に GPU resource を提出し、CPU cache を描画に使用しません。

GPU の color と depth pre-pass は同じ frustum／LOD 入力を使います。
Hi-Z が有効なら depth／shadow の後に、同フレームの Hi-Z で color stream だけを再圧縮します。
通常モデルと共通の保守的 Hi-Z 判定を使い、地形だけの Scene でも hierarchy を生成します。
FidelityFX SPD が使った private heap は共有 heap へ戻してから地形を処理します。
透明モデルは従来の経路を維持し、GPU 地形に透明 material を渡した場合はエラーを記録します。
Shadow は**各 cascade の light-space 範囲と level 0**を使います。カメラ外のチャンクも可視領域に影を落とせます。
カメラ LOD を変更しても shadow geometry は簡略化されません。Cast Shadows と camera layer は
通常のエンジン動作に従います。Frustum が無効な場合は保守的にカリングを迂回します。
GPU 地形の shadow depth 範囲は地形全体の bounds から保守的に拡張し、light-space XY の
チャンク判定は GPU で行います。CPU 高さ snapshot と PhysX の構築は引き続き別途必要です。

正準高さクエリと PhysX は常にフル解像度三角形を使います。LOD 生成後に TerrainCollider を追加／再有効化しても、
追加された代替 index が重複する衝突ジオメトリとして cook されることはありません。
LOD range／設定はキュー済み model snapshot と対になる不変 snapshot です。
再生成、カメラ変更、所有者の破棄によってキュー済み draw の参照先が変わることはありません。

Renderer の Model 統計では CPU 可視／CPU カリング済みチャンクと GPU 候補を区別します。
GPU の可視数と level は同期 readback せず、三角形数と shadow チャンク数には候補の level 0 上限を含めます。
CPU 選択の地形は選択後の数です。これらは GPU 上で最終的に可視な三角形数ではありません。
`RendererStatistics::terrainLodChunks` は CPU 選択だけの内訳、`terrainGpuLodChunks` は GPU frustum／LOD の候補数です。
通常モデル向け `completedOcclusion` 統計には、専用 stream を使う GPU 地形を含めません。
`indirectCallCount` は depth／shadow／color を含む CPU の API 提出数で、GPU の chunk draw 数ではありません。
LOD が削減するのは三角形数であり、vertex buffer の常駐量や
チャンクごとのジオメトリ draw 数ではありません。GPU 経路は可視 draw の数を GPU counter で制限し、
CPU の提出数を地形×pass 単位にまとめます。代替 index range はメモリを増やします。
フル解像度 shadow のジオメトリコストは意図的に維持します。

```cpp
if (!terrain->setLodSettings({ true, 4, 50.0f }))
{
    // エラーがログに記録され、適用済みの Terrain と衝突形状は以前の状態を維持します。
}
```

`getLodSettings()` は適用済み設定を返します。生成前は `getLodSnapshot()` は null で、
生成後は `getModel()` と一致する不変チャンク index range を公開します。
`setLodSettings` は同期の authoring rebuild で、TerrainCollider がある場合はフル解像度での cook も行います。
Inspector の Apply は同じ CPU 準備をバックグラウンドにキューします。どちらも毎フレームの
カメラ更新を目的としていません。距離に応じた選択とカリングでは、毎フレーム cook／mesh 割り当てを
行わず、component state も変更しません。

Payload **version 8** は埋め込み sample、チャンク寸法、マテリアルとともに適用済み LOD 設定を保存します。
Scene/Prefab/Play は独立した生成リソースを復元します。Version 8 の LOD 設定が欠落／無効な場合は
トランザクション方式で拒否します。version 8 以外の payload は拒否します。

## Terrain のバックグラウンド生成 (Phase 7)

Terrain Inspector の **Generate Noise**、**Create Flat**、**Import Heightmap**、
**Apply / Rebuild**、**Apply Terrain Material**、**Apply Chunk Settings**、**Apply LOD Settings** は、
バックグラウンド要求を送信するようになりました。追加のチェックボックスは不要です。
モーダルのファイル選択ダイアログは引き続きメインスレッドで動作しますが、画像 metadata の読み取り／
デコードと、時間のかかる CPU 準備処理は選択後に専用 Terrain worker で実行します。
Material texture reference の登録は owner thread で行い、テクスチャのデコード／upload には
既存の renderer texture 経路を使います。

Worker の処理手順:

1. GPU Perlin/FBM／Flat を GPU mesh に連結します。通常経路は高さを読み戻しません。
   GPU backend は必須です。画像は引き続き WIC でデコードします。
2. 明示的な要求があった場合のみ hydraulic erosion (Phase 8) を適用し、グリッド全体の頂点、
   平滑法線、tangent、UV を生成します。
3. グリッド全体のマテリアル layer weight を計算してから、チャンクに分割します。
   GPU 経路は bounds と LOD topology もここで生成し、検証 status のみ読み戻します。
4. TerrainCollider は描画適用後に別 task で snapshot／cook を行います。
5. 適用済み植生 recipe (Phase 10) の候補・採否・配置を GPU で生成し、準備結果を公開します。

要求は値 snapshot を所有します。Worker は component、Scene、resource registry、
renderer 所有リソース、PhysX scene／actor／shape に**アクセスしません**。
Phase 9 の GPU noise は独立した queue/buffer/fence のみを使います。
Cooking はローカルな parameter/output buffer を使い、不変の byte 列だけを生成します。
Terrain 間で遅延起動のバックグラウンド thread を1つ共有します。
協調動作する frame JobSystem とは独立しているため、frame/job waiter が数秒かかる Terrain build を
誤って実行することはありません。この queue 内の作業は直列で、Terrain／chunk／request ごとに
thread を作成しません。

**Background** 表示には Queued、Height samples、GPU noise、GPU readback、GPU sculpt、Hydraulic erosion、
Mesh、PhysX cooking、Vegetation、Ready to apply、Applied、Cancelled、
Failed が表示されます。これらは処理段階であり、等しい時間の進捗率ではありません。
完了後に build 全体と最終適用の所要時間を表示します。**Ready to apply** は新しい Terrain が
稼働中であることを意味しません。処理中も描画、衝突、サーフェスクエリ、model handle、
適用済み設定、保存済み sample は以前の Terrain を使います。要求を受理した未生成 component も、
自動の同期 fallback を実行したり不完全なデータを描画したりしません。

**Terrain build metrics** は worker の完了後、Source、Mesh、PhysX cooking、Vegetation の
実行済み段階を経過時間と worker thread の CPU 時間で表示します。
CPU 時間は Windows の user/kernel 実行時間で、GPU やスケジューリングの待機を含まず、短い処理は
計測粒度により 0 ms になることがあります。取得できない場合はログにエラーを出し unavailable と表示します。
他 thread や owner thread の CPU 時間は含みません。GPU の処理と fence 待機は段階の経過時間に含まれます。
Compute submission wait は、readback のない mesh dispatch や複数に分割された Sculpt を含む、
成功した compute 提出の fence signal／管理／完了待機の経過時間の合計です。
合わせて提出回数を表示し、ログの `compute_submissions` に記録します。
植生無効の通常背景 build は **1 submission / 0 CPU fence waits** です。
これは Noise／Flat、GPU 高さの再利用／Sculpt、mesh、chunk/LOD を含む件数で、物理・CPU snapshot の別 task は含めません。
GPU 植生生成は追加の1提出です。Readback wait and copy は提出後の
fence 待機と CPU コピーの合計で、Sculpt では途中 batch の待機も含み、段階時間の内数です。
GPU timestamp ではなく、CPU と GPU の
処理時間を分離するものではありません。Readback は Heights、Sculpt、Vertices、Chunk metadata、
LOD indices、Vegetation、Topology status の論理 payload ごとに回数と byte 数を表示します。Sculpt 矩形の複数行コピーは
1 payload と数え、timestamp query や診断ツールの転送は含めません。中止／失敗時は記録済みの
readback と実行済み段階のみを表示します。
GPU noise／Sculpt と mesh を連結する場合、座標・stamp 準備、GPU 処理、最終 validation は Mesh 段階に含まれます。
通常 GPU build の chunk/LOD dispatch と最終 status 待機は、連結した Mesh 段階に含まれます。
Render model preparation はバックグラウンド結果の適用前に行う、Renderer の model cache 作成と
頂点／index upload の CPU 経過時間で、Apply 時間の内数です。GPU timestamp や GPU 実行完了時間では
ありません。同期 API の適用は対象外です。
別途表示する GPU noise／mesh／vegetation は、それぞれ compute queue の timestamp 差です。
noise は dispatch と、連結時の resource transition を含み、mesh と vegetation は dispatch を計測します。
同一 build 中の再生成や複数植生レイヤーは各項目に合算します。GPU queue の待ち時間、
readback、CPU 準備、描画は含みません。timestamp の初期化に失敗した項目はログに警告を記録し、
表示しません。
Height samples は成功した build に残る CPU 高さの論理データ量です。Generated GPU
mesh buffer は全体グリッド、chunk/LOD index、chunk metadata buffer の論理サイズの合計です。
これらには allocation overhead、一時領域、旧地形、PhysX、植生、texture は含まれず、
総 RAM／VRAM 使用量でもピーク値でもありません。同期 API の build は対象外です。

GPU mesh の生成時は入力の正規化高さ buffer を保持し、寸法・高さ変換・material／chunk／LOD／
植生の再構築、植生候補の GPU 生成、および GPU ブラシ編集に再利用します。画像や既存 sample は最初に CPU から
upload します。明示的な CPU Model API では GPU snapshot を取得します。
GPU-only build は resource／寸法／device／state を検証し、CPU sample 比較を要求しません。高さ buffer の保持量は上記の
Generated GPU mesh buffer には含まれません。

GPU Noise／Flat と再構築は GPU 高さを正準とし、CPU 高さ snapshot と PhysX cook を待たずに描画を適用します。
Noise／Flat → mesh → topology の間に CPU 待機はありません。
Topology 検証 status の4-byte readback は、失敗時の旧 Terrain／revision 維持と Sculpt 無変更判定のため、
**明示的な例外**として残します。背景生成は GPU 完了を非ブロッキング確認してから読み取り、
通常生成の明示的な CPU compute fence 待機は0回です。
GPU ブラシは不変高さから新しい GPU 高さを生成し、変更検出・mesh・topology まで同じ提出で実行します。
通常 Sculpt build の変更矩形 readback／CPU 変更検出はありません。Sculpt API 自体の開始にも CPU snapshot は不要です。
通常植生は候補・間隔判定・安定順圧縮・配置 Matrix・描画件数を GPU 上に保持し、readback しません。
有効な layer がある場合は4 layer を追加の1 compute submission で処理し、公開前にその完了も非ブロッキング確認します。
その場合も payload は topology status の **1 payload / 4 bytes** のみですが、
提出は計2回ですが、背景生成の明示的な CPU fence 待機は0回です。
通常の侵食も GPU 高さ → 格子侵食 → mesh → topology を1回の提出で連結し、高さを readback しません。
通常 readback を厳密に0 bytesへ変更することは、検証／revision 契約を変更する別の設計判断です。
保存、CPU 地表 query、互換 Model、植生 snapshot、PhysX だけを CPU 境界として残します。
Inspector の GPU erosion 時間は侵食専用 timestamp です。CPU の Mesh 時間は連結した GPU 処理と最終待機を含みます。
material／texture や各 frame の描画準備、総メモリの計測はまだ含まれません。
既存 Frame Profiler の描画時間と GPU 時間はフレーム全体の値です。

### GPU 移行の完了条件とベースライン

最終目標は、通常の GPU Terrain 生成・Sculpt・侵食・植生配置・描画が CPU readback を必要としないことです。
保存、PhysX、明示的な CPU API が必要とする snapshot の readback は許容します。描画はそれらを待たずに
新世代を使います。CPU query・物理は snapshot 更新まで旧世代を使い、保存は現在の描画世代を待つ契約です。
この世代分離と、背景生成の非ブロッキング検証は実装済みです。
完了条件では topology status の **1 payload／4 bytes** を許容する方針を採用しています。
GPU 処理自体の完了、GPU queue の依存関係、driver 内部の提出処理まで不要になるわけではありません。

次の条件を満たした場合に通常経路の GPU 常駐化を完了とします。

- GPU backend の通常生成、変更あり／無変更 Sculpt、侵食、植生有効の再生成で、
  topology status は **1 payload / 4 bytes**、他の Terrain readback は **0 payload / 0 bytes**。
  保存・物理・明示的 CPU API の snapshot と診断用 timestamp は別途扱います。
- 通常の背景 GPU build の `cpuFenceWaitCount` と `submissionWaitMilliseconds` は **0**。
  GPU の完了は非ブロッキング確認し、失敗・キャンセルでは旧 Terrain を維持します。
- 描画のみのフレームでも同じ除外条件の Terrain 処理の readback が **0 payload / 0 bytes**。
  描画、shadow、Hi-Z 有効／無効を検証します。
- GPU 処理は CPU snapshot や readback の完了待ちをせずに次の GPU 段階へ進み、描画できること。
  GPU queue 間の正しい依存関係と、旧 resource の fence による寿命保持は必要です。
- 保存、PhysX、CPU query の snapshot の世代が明確で、キャンセル・失敗・連続編集・終了時にも
  誤った世代の適用や resource の早期解放をしないこと。
- 地形の境界、LOD、Sculpt、植生、保存／再読込、衝突について移行前の契約を満たすこと。
  配置や侵食の規則を変更する場合は別途互換性を決めます。

時間の数値目標は未設定です。まず同一環境で以下の手順を記録し、後続 Step ごとに比較します。

1. GPU 名・driver、Debug／Release、解像度、VSync、camera、shadow／Hi-Z 設定を控えます。
   他の描画負荷を変えず、同じ scene と camera で比較します。
2. Terrain サイズ 257×257 と 1025×1025、同じ Noise seed と設定、chunk／LOD 設定を使います。
   Collider と植生は無効・有効を分け、各条件で GPU Noise、変更あり Sculpt、Rebuild を測ります。
   Sculpt は brush 設定と開始／終了位置を固定し、各試行前に同じ高さへ戻します。
3. 各条件で warm-up 後に最低5回実行し、**Applied** になってから **Terrain build metrics** の
   **Log Terrain Metrics** を押します。ログには build／apply、各 worker 段階、readback の種類別
   件数・bytes、compute 待機、取得可能な compute timestamp、直近のフレーム全体の時間が出ます。
   失敗・キャンセル結果は成功結果と混ぜず、操作・設定を別途記録してください。
4. **Performance Profiler** で安定した描画フレームの GPU frame、Build Render Queue、
   Prepare Draws、Record Commands、Render Fence Wait を記録します。これらは Terrain 単独ではなく
   フレーム全体の値です。対象 Terrain なしの同条件も測定し、他の描画負荷と区別してください。
   GPU frame は遅延回収され、ログには対応する frame ID を記録します。
5. 各条件の中央値と最大値を比較します。`Log\Engine.log` は既定では起動時に消去されるため、
   次の起動前に保存してください。ログ出力を無効化している場合はボタンから保存できません。

種類別 readback 計測は1要求の値です。テスト専用の累計 API／atomic counter は削除しました。
CPU と GPU の時間や submission wait は重なり得るため合算しません。これらは現在のボトルネックを
比較する計測であり、実行環境や描画時間の保証ではありません。

### 非ブロッキング完了と計測

背景処理は C++20 coroutine で GPU 完了時点まで中断します。専用 worker は未完了の場合に
condition variable を最長1 ms指定で待機し、fence の完了値を確認して同じスレッドの continuation を再開します。
OS の scheduling により実際の再確認間隔は長くなり得ます。GPU fence の CPU event 待機ではありません。
中断中の backend lock、command list、scratch、入力、出力を保持し、キャンセル／終了でも
提出済み処理が完了するまで解放しません。単一 worker と内部直列化は維持します。
検証後だけ Ready／適用へ進み、Sculpt 無変更は revision を進めません。
同期の `buildTerrain`／GPU 互換 API、保存、PhysX snapshot は従来の同期境界を維持します。

Inspector／ログは以下を分けます。

- `cpuFenceWaitCount`：compute retirement の未完了 fence に対する明示的 CPU 待機回数。
- `completionMilliseconds`／`completionPollCount`：非ブロッキング GPU 完了確認の wall latency／中断後の確認回数。
- `submissionMilliseconds`：GPU-only queue の提出・bookkeeping の CPU wall 時間。
  driver／D3D12 validation 内部の stall を含み得るため、**CPU fence 待機0をCPU提出時間0と解釈しない**でください。
- worker wall、`GetThreadTimes` の thread CPU、既存 GPU timestamp は別の値です。
  この環境の thread CPU 計測は約15.625 ms単位に量子化され、小さい要求で0／15.625 msになります。
  GPU timestamp の合計は計測した Noise／mesh／侵食／植生のみで、topology と Sculpt stamp の全時間ではありません。

Terrain テスト／専用 runner／一時ベースラインは削除しました。計測は上記 Inspector と Frame Profiler を使います。
GPU／driver／他プロセス／validation の影響を受けるため、絶対時間や FPS 改善は保証せず、
上記の readback・待機・世代・描画の契約を完了判定に使います。

ゲーム／描画／physics の処理をすべて join した後、`Window::run` は
`TerrainGenerationQueue::applyCompleted()` を呼び出します。Worker の完了を待つことはなく、
1フレームで適用を試みる準備済み Terrain 結果は**最大1件**です。新しい heightmap、ジオメトリ、
マテリアル、チャンク／LOD 設定、noise recipe をまとめて確定する前に、resource 登録と
PhysX snapshot 要求を staging します。通常の Window 実行では GPU 地形の resource を検証します。
失敗した場合は旧地形を保持します。material／texture と植生モデルの GPU 準備は
まだ遅延実行され、同期 API の適用もこの事前準備の対象外です。独自の GPU 対応 caller が
バックグラウンド結果を適用する場合は、`applyCompleted` に model preparation callback が必要です。
GPU 地形の callback には GPU resource と無効な Model handle が渡される場合があります。
無効入力、デコード／cook の失敗、backend の失敗時は、
以前の適用済み Terrain を維持して診断を出力します。Build 中に TerrainCollider の有無が変わった場合は
結果を明示的に拒否します。現在の構成で再度要求してください。メインスレッドで予期せず recook することはありません。

**各 component では最後に受理した要求が優先されます。** 新しい要求は待機せず古い要求をキャンセルします。
キャンセル済みの待機入力は除去され、実行中の build は結果を破棄します。
Erosion は droplet/step ごと、noise は sample row ごと、cooking は chunk ごとに確認し、
残りの処理は CPU stage 間でキャンセルを確認します。WIC decode と個々の CPU stage／cook 済み chunk は
強制中断しません。送信済み GPU dispatch は worker の compute fence 完了後に buffer を再利用します。
GPU 作業を強制中断するのではなく、その出力を破棄します。**Cancel Terrain Generation** は
すでに Ready の出力も破棄します。無効な要求は有効な処理を置き換えません。同じ component に対する
同期編集／読み込み／複製が成功すると、保留中の非同期結果は無効になります。
破棄／削除時は callback が owner にアクセスする前にキャンセルし、ライフサイクル上の無効化時も
実行中のゲームプレイ build をキャンセルします。同じ GameObject GUID の置換 component に、
古い component の結果が適用されることはありません。

各 Apply ボタンは適用済み heightmap と**その他の適用済み設定**に、そのボタンの下書きを加えて取得します。
Mesh 生成／インポート／平坦化／noise 生成では mesh 寸法の下書きも取得します。
要求は以前の保留中 Apply と暗黙に統合されません。複数設定を同時に変更する場合は、
希望する完全な構成を `requestRebuild` で送信してください。送信後に下書きを編集しても取得済み build は
変わらず、完了時にも新しい Inspector 下書きを上書きしません。Scene/Prefab/Play snapshot には
適用済みデータのみを含みます。保留／キャンセル済み要求、進捗、未適用の下書きは保存、複製、
再実行されません。Phase 7 は payload **5** を維持し、Phase 8 では正準 sample とともに
最後に適用された erosion recipe を保存するため **6** を使用します。

既存の即時返却 API (`setTerrain`、`generateNoise`、`setMaterialSettings`、
`setChunkSettings`、`setLodSettings`) は同期の成功／失敗動作を維持します。
新しい owner-thread API が返すのは完了ではなく**要求の受理結果**です。

```cpp
if (terrain->requestNoise(recipe, meshSettings))
{
    // 現在の Terrain を使い続けます。後続の owner-thread update で:
    const auto status = terrain->getGenerationStatus();
    // status.stage == TerrainGenerationStage::Applied の場合のみ結果が有効です。
}
```

追加 API は `requestTerrain`、`requestFlat`、`requestHeightmap`、`requestRebuild`、
`cancelGeneration` です。既存の component API と同様、Scene、描画、その他の owner 操作と
直列化する必要があります。独自 loop では、ゲーム／描画／physics の作業をすべて join した後に
`TerrainGenerationQueue::applyCompleted()` を呼び出し、`PhysicsSystem::shutdown()` **より前**に
`shutdown()` を呼び出してください。Shutdown は worker をキャンセルして join しますが、
component の破棄や通常のキャンセルでは join しません。通常のエンジン loop と shutdown には
すでにこの処理が組み込まれています。

**制限:** この段階でフレームから取り除くのは時間のかかる CPU 準備処理であり、最終適用の全コストではありません。
PhysX shape の作成／接続と、renderer が最初に行う GPU buffer/texture upload は、
既存の安全なタイミングで同期実行されます。そのため大きな結果では適用／upload 時に一度だけ
急な負荷が発生することがあります。16 ms/frame を保証する streaming システムではありません。
生成中は以前の Terrain と独立した置換用データをメモリに保持するため、ピーク RAM が増加します。
チャンクは常駐し、段階的な GPU upload、距離に応じた streaming、部分的な Terrain 編集には対応しません。

## 水力侵食 (Phase 8)

Terrain Inspector で **Hydraulic Erosion** を開き、**Apply Hydraulic Erosion** をクリックします。
この操作は**適用済み**高さを明示的に侵食します。未適用の下書きではなく、
他の**適用済み** mesh/material/chunk/LOD 設定を使います。通常 GPU build は不変 GPU 高さを入力に、
侵食、mesh 全体、法線、tangent、layer weight、chunk、LOD を同じ compute command list で生成します。
Noise／Flat 生成にも直接連結でき、中間の高さ readback／CPU fence 待機はありません。
最後の4-byte topology 検証 status に侵食のエラー bit **8** を合流し、正常完了した結果だけを公開します。
以前の描画 resource は変更せず、失敗・キャンセルでは旧 Terrain を維持します。
PhysX は別 worker task の非同期高さ snapshot からフル解像度の衝突を作り、現在 revision のみ適用します。
CPU query／物理は更新完了まで旧世代を使用し、保存だけは現在の描画世代の snapshot を待ちます。

### 通常 GPU 経路の格子 Hydraulic

従来の逐次 droplet と一致させず、並列の固定4近傍格子方式を使用します。
`Droplets` 個の seed hash を頂点へ分配する整数 atomic 降雨の後、固定時間刻み **0.125** で
flux → 局所侵食／堆積 → donor の水・土砂 gather を `Lifetime` 回実行します。
浮動小数点 atomic は使わず、固定近傍順・固定 reduction 順を維持します。

- **Droplets** は降雨単位の個数です。各単位は `Initial Water` を1頂点へ加え、解像度で自動調整しません。
- **Lifetime** は格子時間ステップ数、**Radius** は高さ勾配の中心差分 stencil 半径です。
- **Inertia** は前ステップの方向別 flux の保持率、**Initial Speed** は最初のステップの flux impulse です。
  **Gravity** は高さ＋水面差から flux を加速し、各頂点の流出量をその水量以下へ制限します。
- 容量は勾配、流速、水量、`Sediment Capacity` から求めます。侵食は高さ0、堆積は高さ1で制限し、
  実際に FP32 高さが変わった量だけを土砂収支へ加減します。堆積の丸め超過は1 ULP 下へ補正します。
- 端は開放境界で、水と運搬土砂を排出します。蒸発は水だけを減らし、終了時の残存土砂は
  各頂点へ堆積します。高さ1の容量を超える分と表現できない端数は排出収支へ計上します。
  最小正規 FP32 値 `1.17549435e-38` 未満の水は乾燥として水損失へ計上し、
  reciprocal の overflow と乾燥頂点の古い flux による NaN を防ぎます。
- Mesh 寸法、height scale／offset、object transform は正規化高さの侵食結果に影響しません。
  高さ sample と現在の height transform による Y は新しい GPU 高さ resource に保持します。

**再現性:** 同じ入力、recipe、GPU、driver、ビルドでは高さと budget が bit 単位で一致します。
異なる GPU／driver／compiler や CPU droplet との bit 一致は保証しません。厳密に維持する場合は
保存済み sample を使い、別 backend で recipe を再実行しないでください。

`TerrainGpuMeshData::erosionBudget` は32-byte の GPU 診断用 `TerrainGpuErosionBudget` です。
`eroded, deposited, exported, initialHeight, finalHeight, initialWater, finalWater, lostWater` の8個の FP32 値を保持します。
通常描画／Inspector はこの buffer を readback しません。明示的診断では以下の収支を確認できます。

- `finalHeight + exported ≈ initialHeight`
- `eroded ≈ deposited + exported`
- `finalWater + lostWater ≈ initialWater`

GPU の処理コストは降雨数と `grid samples × Lifetime` に応じて増え、最大解像度と最大寿命の同時指定は
重くなります。記録時は各ステップでキャンセルを確認しますが、提出済み GPU 処理は fence 完了まで保持します。
侵食 PSO は必須で、欠落は backend 初期化エラーです。黙って CPU の別結果へ置き換えません。

### パラメーターと CPU 境界

旧 CPU droplet solver は廃止しました。侵食は常に上記 GPU 格子方式です。
保存・CPU 地表 query・PhysX・互換 Model は侵食後の GPU 高さ snapshot を取得し、
CPU で侵食を再実行しません。

| パラメーター | 既定値 | 許容範囲 |
|---|---:|---|
| Seed | 0 | uint32 |
| Droplets | 5000 | 1..1000000 |
| Time Steps | 64 | 1..256 |
| Slope Radius | 3 | 1..8 cells |
| Inertia | 0.05 | 0..1 |
| Sediment Capacity | 4 | 0.01..100 |
| Minimum Slope | 0.001 | 0.00001..1 |
| Deposition / Erosion Rate | 0.3 / 0.3 | 0..1 |
| Evaporation | 0.01 | 0..1 per step |
| Gravity | 4 | 0..100 |
| Initial Water | 1 | 0.01..10 |
| Initial Speed | 1 | 0..10 |

降雨数は解像度に応じて**自動調整されません**。GPU コストは降雨数と格子の時間ステップ数に応じて増えます。
提出済み GPU 処理は完了まで保持し、PhysX snapshot と最終適用には Phase 7 の制限が引き続き適用されます。
**Reset Erosion Draft** は未適用のコントロールのみをリセットします。

```cpp
TerrainErosionSettings erosion;
erosion.seed = 723;
erosion.droplets = 5000;
if (terrain->requestErosion(erosion))
{
    // 要求は受理済みですが、未適用です。通常の owner-thread update で getGenerationStatus() を確認します。
}
```

`TerrainComponent::applyErosion` は GPU 処理の完了を待ち、成功／失敗をトランザクション方式で返します。
Component API は無効な要求では保留中の処理を維持し、
新しい処理の置換／受理が成功した場合に限り古い処理をキャンセルします。

**永続化と累積編集:** 現行 Payload **8** は実際に侵食された sample と最後に正常適用された recipe を保存します。
Version **1..5** は sample を変更せず読み込み、erosion control を既定値にします。
Scene/Prefab/Play の複製で侵食処理を再実行することはありません。通常の Rebuild、material/chunk/LOD の変更、
save/load、noise／画像／平坦化による置換で自動的に侵食することもありません。
侵食を適用するたびに成功した変更が累積します。別の処理が保留中に送信した要求は、すべて現在の
適用済み sample を取得します。保留中の結果に連鎖適用するのではなく、既存の要求を置き換えます。
保留中要求と Inspector の新しい下書き編集は保存されません。
侵食の undo/history、雨量 mask、Terrain 間の水流、リアルタイム水描画には対応しません。

## GPU Terrain Noise (Phase 9)

Terrain Inspector の **Generate Noise** をクリックします。
`generateNoise`／`requestNoise` は Perlin/FBM recipe と mesh 寸法の下書きを取得し、GPU で生成します。
未初期化や GPU 失敗はログに記録し、以前の地形を維持します。
重複していた GPU 専用ボタン／要求 API と CPU Noise generator は廃止しました。

```cpp
if (terrain->requestNoise(recipe, meshSettings))
{
    // 要求は受理済みです。status.stage == Applied になるまで以前の Terrain を使い続けます。
}
```

`TerrainNoise.hlsl` は8x8 thread の Compute group を実行し、グリッド外の thread を除外して、
各 sample の正規化 float 値と変換後の高さを structured UAV に書き込みます。既存の noise parameter 全範囲、
すなわち長方形の2..1025 grid、Perlin/FBM、uint32 seed、負の offset、12 octaves、
大きな frequency/lacunarity に対応します。dispatch の CPU 入力準備では、分離可能な各軸の座標分解に
double 精度を使います (`O((width + height) * octaves)`)。符号付き64-bit の格子 cell と
小数 offset を個別に upload するため、大きな offset／高 octave でも float 座標が潰れません。
Hash、勾配、5次補間、octave の累積、正規化は shader 内で実行します。
Hash 演算は32-bit pair と正確な下位64-bit 乗算を使い、任意の GPU double／Int64 機能には依存しません。
この座標分解は CPU の double 精度を要するため現時点では残します。mesh の位置・UV 軸も CPU で
各軸につき一度準備し、CPU のサーフェスクエリ／PhysX と同じ頂点座標を使います。
GPU 上での軸生成や、optional な GPU double 対応は未実装です。

GPU の補間／累積には CPU の double ではなく float を使います。同じ shader/device/build では、
同じ GPU recipe から正確に同じ sample が得られますが、異なる device/build 間で bit 単位の一致は
保証しません。
サーフェスを厳密に維持する必要がある場合は、別 backend で recipe を再生成せず、保存済み sample を使ってください。

Renderer は独自の D3D12 device 上に `TerrainGpuNoise` backend を1つ初期化します。
この backend は Noise／Flat の不変 PSO を保持し、`TerrainGpuMesh` が所有する **COMPUTE queue** と
command list に GPU-only の生成処理を記録します。座標 upload と GPU 高さ buffer は呼び出し側が保持します。
未使用だった独立の同期生成 API と専用 queue／fence／command list／readback／GPU 計測リソースは廃止しました。
通常生成の GPU 計測は引き続き `TerrainGpuMesh` の profiler が担当します。
Owner-thread での要求受理と `applyCompleted` は compute fence を待ちません。
要求の完了に renderer frame は不要です。Noise／Flat の記録呼び出しは内部で直列化されます。
旧 Noise／Flat の CPU 高さ取得分岐、CPU 比較、readback storage の切替フラグと出力引数も削除しました。
GPU 高さの CPU 取得には、保存・物理・CPU API の専用 snapshot 境界を使用します。

通常 GPU noise 要求では、同一 command list に noise、任意の GPU 格子侵食、mesh、chunk/bounds/LOD index を
続けて記録し、**1回の compute submission** で実行します。中間で CPU readback や fence を待ちません。
全 GPU 段階の後で完了を非ブロッキング確認し、4-byte の検証 status だけを取得します。
CPU 高さと PhysX は別 snapshot task で取得します。CPU 互換 model は `getModel()` で明示的に取得します。
平坦地形は GPU 初期化後、compute shader で高さを生成して同じ command list の mesh／topology に渡します。
通常 Flat build では CPU 高さ snapshot を作成せず、GPU の高さを正準とします。
画像は引き続き WIC で CPU デコードし、normalized sample を GPU に upload
して mesh と植生候補に渡します。画像デコード自体は GPU 化されていません。
その後フレーム境界の transaction で Terrain を置き換えます。保存は現在の描画世代の snapshot を待ち、
高さ query と衝突は各々の完了済み世代を使用します。現行 Payload は **8** です。
正準 sample と既存の noise/erosion authoring recipe を保存し、queue、GPU handle、実行方式は保存しません。
Scene/Prefab/Play/再構築時は保存済み高さから mesh と chunk/LOD を再構築し、
noise/erosion recipe 自体は再実行しません。

最後に受理した要求を優先する動作、無効入力時の既存データ保持、キャンセル、進捗、
新しい Inspector 下書きの保持、適用済みデータのみの保存は Phase 7 の仕様を維持します。
GPU 処理の失敗はログに記録して以前の Terrain を保持し、**CPU へ黙って fallback することはありません**。
**GPU noise** と **GPU readback** は処理 stage であり、進捗率ではありません。
表示される build 時間には CPU 座標準備、GPU 送信／待機／readback、その後の CPU Terrain 処理を含み、
GPU timestamp のみの時間ではありません。送信済み GPU 作業は強制キャンセルしません。
所有者が破棄された場合も compute fence の完了まで buffer を保持します。
Queue shutdown は renderer/device shutdown より前に worker を join し、その後 backend を drain/release します。
`DX12Renderer::finalize` がこの順序を保証します。独自 caller も同じ順序にし、
backend の initialize/shutdown を同時に呼び出さないでください。

通常の shader build は DXC 1.10.2611 と Shader Model 6.6 で全 shader をコンパイルします。
Terrain noise、mesh、vegetation 生成／配置 Compute Shader を含むため、実行環境は
Shader Model 6.6、Resource Binding Tier 3、Root Signature 1.1 に対応している必要があります。
Editor のホットリロードとカスタム PostProcess のコンパイルも 6.6 を使用し、Bindless は維持します。
起動時の Shader Model 照会は、ランタイムが未知のバージョンを `E_INVALIDARG` で拒否した場合のみ
低いバージョンで再試行します。6.6 未対応やその他の照会エラーはログに明示して初期化を停止します。
以前の 6.10 の CSO は通常のビルドで再生成されます。配布する CSO も更新してください。
Display 変換の定数は使用する 16 要素のみを渡し、Bindless の graphics root constants の上限を
超えないようにします。定数／OCIO binding の不正はテクスチャ競合とは区別してログに記録します。
配布物にも含めてください。必須の rendering shader と同様、CSO の欠落／無効時は初期化に失敗したことを
明示します。Vegetation PSO 群は任意ですが、利用できない状態で植生を有効にすると明示的に失敗します。
CPU placement への fallback はありません。
Terrain PSO は処理中不変であり、この段階では hot reload しません。
Shader の変更を反映するには再ビルドして再起動してください。

**制限:** GPU 生成した高さは保存・CPU クエリ・PhysX のため readback します。
通常構築では topology の検証 status を 4 bytes 読み戻します。chunk metadata は明示的な CPU API の
要求時だけ、頂点と全 LOD index は Model API の要求時だけ readback します。
GPU noise の高さは任意の GPU 侵食と mesh dispatch で直接参照され、その頂点を同じ提出の topology dispatch が使います。
通常 build は高さを読み戻しません。明示的な CPU snapshot は normalized 高さと生成時の変換後 Y を検証し、
不一致はエラーとして扱います。Mesh は現在の height scale／offset を適用し、GPU 高さを再利用します。
Sculpt は現在の変換と一致する GPU buffer のみを再利用します。
適用前に検証 status の非同期 readback が必要です。背景生成は CPU compute fence を待機しません。
GPU mesh の頂点は複数 chunk と LOD でも Renderer が共有し、GPU が生成した global index を直接参照します。
GPU が常駐 chunk bounds を使って frustum 判定を行い、camera 別 LOD を選択します。
Depth/color は同じ選択結果となり、Hi-Z の色描画コマンドも GPU 選択の index range を引き継ぎます。
Shadow は各 cascade の独立した frustum とフル解像度 range を使います。
layer weight は GPU 計算結果をそのまま使い、狭い傾斜ブレンドでも CPU mesh upload に切り替えません。
Compute queue の出力は `COMMON` へ戻し、compute fence の完了後に公開します。
Direct queue の頂点・インデックス読み取りには buffer の暗黙的な state promotion を使います。
`GENERIC_READ` は描画専用 state を含むため、Compute Command List の遷移先には指定しません。
画像デコード、要求時の CPU 互換モデル構築と index のローカル化、CPU 地表 query、PhysX cooking は CPU 境界です。
旧 CPU mesh／chunk／LOD／Noise／侵食／植生／ブラシ生成と headless fallback は削除しました。
Runtime 起動時の Scene 読み込みは Renderer／Terrain GPU backend 初期化後に行い、
保存済み Terrain の復元が旧 CPU 生成へ依存しない順序にしました。
距離 streaming と GPU viewport picking は未対応です。
GPU 作業は同じ hardware 上の描画と競合します。独立 queue でも同時実行、速度向上、特定 frame budget は
保証されません。Readback と旧／置換 Terrain によってメモリ使用量が増えます。
PhysX shape の最終接続と Renderer の初回 upload では、依然として適用時に負荷が発生する場合があります。

## 自動植生配置 (Phase 10)

**範囲:** `TerrainComponent` が所有する、明示的に有効化する seed 指定の静的 Model 散布です。
独立した4レイヤーを使います。植物ごとの GameObject や PhysX shape、風による変形、streaming、
植生専用の距離 LOD は作成しません。既存の静的 Model 向け frustum／layer／shadow カリング、
対応する opaque/alpha-test を GPU 配置 buffer と GPU 件数による ExecuteIndirect で描画します。
GPU layer は保守的な全体 bounds で frustum／shadow カリングします。既存の1 CPU instance 用 Hi-Z 圧縮には
渡しません。植物ごとの GPU カリングは別の対応です。
GPU layer の Transparent material は明示的な非対応エラーにし、以前の Terrain と植生を保持します。

1. 既存の Model tool で静的 `.model`／`.mdl` asset を準備して保存します。上方向を +Y とし、
   原点を植物の根元に置きます。Model の mesh、node、埋め込み／既定 material、
   alpha-test material はそのまま保持されます。
2. **Terrain Vegetation** を展開して **Enable Vegetation** を有効にし、
   4つの **Vegetation Layer** のいずれかを開いて有効化し、**Select Model...** を選択します。
3. Seed、density、最小間隔、最大 instance 数、正規化 height/slope 範囲、一様 scale 範囲、
   根元 offset を設定します。Yaw は全周からランダムに選びます。
   **Align To Surface Normal** を有効にすると local +Y を幾何学的な三角形法線に正確に合わせます。
   無効の場合は植物を垂直に保ちます。Root offset は選択した上方向に沿って適用します。
   Shadow は layer ごとに設定でき、Terrain surface の Cast Shadows 設定とは独立しています。
4. **Apply Vegetation** をクリックします。置換全体が成功するまで以前の Terrain と植生を有効なまま保ちます。
   **Reset Vegetation Draft** は未適用の編集のみをリセットします。既存のキャンセル／最後に受理した要求を
   優先する動作と、新しい Inspector 下書きの保持は植生にも適用されます。

**配置規則:** 寸法、間隔、scale は Terrain の local 空間です。Height filter は height scale が0でも
元の正規化済み三角形補間 sample を使います。Slope には実際の local 幾何法線を使います。
Height/slope 範囲の境界値も含みます。接地位置は双線形補間ではなく、mesh の正確な
`a,c,b; b,c,d` 対角線に従います。Object／親の平行移動、回転、非一様 scale、反転は描画時に合成され、
seed や instance 配置を変更しません。

有効な各 layer について、worker は `ceil(sizeX * sizeZ * density)` 個の一様乱数 XZ 候補を
決定的な index を持つ候補として評価します。GPU 経路では Height/slope の条件外、または**自分より小さい index の
filter 通過候補**との距離が Minimum Spacing 未満の候補を除外します。先行候補自身が間隔条件で除外されていても
後続を除外する、並列化優先の規則です。従来の「受理済み候補だけで逐次判定」より疎になる場合があります。
間隔は root offset 適用**前**の Terrain surface anchor で確認し、
layer ごとに独立して判定します。layer 間や Model bounding box 間では判定しません。
したがって `density` が決めるのは**候補数の上限**であり、最終的な配置数ではありません。
Filter／間隔条件により配置数は減少します。GPU 圧縮は index 順を維持し、先頭 `maxInstances` 個までを保持します。
同じ seed／規則の layer は意図的に同じ配置になります。分布を変えるには異なる seed を使用してください。

GPU 経路では seed から候補位置・向き・scale を作り、三角形 surface sample、height/slope filter、
空間 hash の構築と9隣接 cell の間隔判定、block prefix sum による安定順圧縮、最終 row-major Matrix を
Compute Shader で生成します。filter 通過候補の hash list を使うため、hash 挿入順が異なっても採否は同じです。
件数は GPU buffer に残し、描画時に GPU-to-GPU copy で indexed indirect 引数へ設定します。
Model node → local placement → Object／親 world の順に合成し、color／depth／shadow で同じ配置を使います。
GPU generation と frame slot は不変 placement を保持し、direct queue fence 完了前に破棄しません。
GPU と CPU の浮動小数点演算差により、filter／間隔境界付近の採否が異なる場合があります。
GPU submission の失敗は build を失敗させ、適用済み Terrain を保持します。

`getGpuVegetationPlacement()` は GPU 世代だけを返し、readback しません。
`getVegetationPlacement()` は明示的な同期 CPU 互換境界として、**現在の適用済み配置**の件数／Matrix を
初回だけ readback して cache します。Inspector と通常描画はこの API を呼びません。
GPU pipeline が利用できない場合は明示的に失敗します。CPU の逐次候補生成・採用・配置は廃止しました。

範囲は、local XZ 面積あたり density **0..100**、spacing **0.1..10000**、
layer ごとの最大 instance 数 **1..25000** (Terrain 全体で **100000**)、
正規化 height **0..1**、slope **0..90度**、scale **0.001..1000**、
root offset **-1000..1000** です。各 layer の候補数は最大 **100000** です。
上限を超える場合、黙って切り詰めたり無制限の処理を続けたりせず、明示的に失敗させます。
無効な layer の数値 field も検証します。Density 0 は有効で、instance を生成しません。
この上限は安全のための制約であり、可視モデル100000個が frame budget に収まる保証ではありません。

**再生成と永続化:** 通常の高さインポート、flat/noise/GPU 生成、侵食、mesh/material/chunk/LOD 再構築では、
現在の**適用済み**植生 recipe を取得し、更新後の正準 sample に対して配置を再計算します。
Chunk/LOD の変更は分布に影響しません。`setVegetationSettings` は同期処理です。
`requestVegetation` は専用 Terrain worker の GPU 処理で準備します。配置処理は Scene object や asset manager に
アクセスしません。Model/material の読み込みと最終登録は owner thread で行います。
Model が見つからない、または skinned model の場合は明示的に失敗し、以前の mesh、植生、PhysX を
まとめて保持します。Asset の読み込み、physics shape の接続、GPU 初回 upload では、
引き続きフレーム負荷が生じることがあります。

Payload **7** は正準 height sample とともに、適用済み recipe と Model path を保存します。
Version **1..6** は植生を無効として移行します。Scene、Prefab、Play／複製では保存済み sample と recipe から
同じ local transform を再構築します。保留中の作業や新しい Inspector 下書きは保存されません。
植生で使う Model asset path は Model Renderer と同じ、作業ディレクトリ基準／絶対パスの参照規約に従います。
Model asset と material/texture の依存アセットも配布してください。Model/material は manager が共有する
resource であり、個々の植生 layer が所有したり unload したりしません。
キュー済み instance/model/material snapshot は再生成や Scene 破棄後も不変かつ有効です。
Model／既定 material の変更を反映するには植生を再適用してください。

## Terrain Sculpt Brush (Phase 11)

Terrain Inspector の **Sculpt** を開き、**Enable Sculpt Mode** を有効にします。編集状態で Terrain を1つ選択し、
Game view 上で左マウスをドラッグすると地形を編集できます。ブラシ円は Terrain の実際のサーフェスに沿って
表示されます。TerrainCollider がなくても編集でき、選択中の Terrain の三角形だけを対象にします。
ゲーム再生中、Terrain が無効、または Terrain build が保留中の場合はストロークを開始しません。

| ブラシ | 動作 |
|---|---|
| Raise / Lower | 各ブラシ stamp で Terrain-local 高さを設定量だけ増減します。 |
| Flatten | ストローク開始地点の正規化高さへ、Strength と Falloff に応じて近づけます。 |
| Smooth | 3x3 Gaussian 近傍平均へ、Strength と Falloff に応じて近づけます。 |

Radius は Terrain-local XZ 単位です。Raise/Lower の Strength は stamp ごとの local 高さ単位、
Flatten/Smooth の Strength は0..1のブレンド率です。Falloff は0..1で、距離に応じた重みは
`(1 - distance / radius)^(1 + 4 * falloff)` です。0は線形、1は中心寄りに作用します。
ストローク内の stamp は補間し、ポインターが Terrain 外へ出た場合は離れた位置を線で結びません。
Height Scale が0の Terrain は編集できません。

マウスを離した時点でストロークをバックグラウンド Terrain build へ送ります。GPU backend が初期化済みなら
不変の適用済み GPU 高さから新しい buffer を作り、stamp を順に GPU で適用します。
Smooth は各 stamp の変更前の近傍を参照し、Flatten は最初の stamp 地点の三角形高さを GPU 上で取得して
ストローク全体で固定します。Height Scale／Offset の変更後も、正規化 GPU 高さから現在の変換で Y を再計算します。
**Sculpt → mesh → GPU 変更検出 → topology を1回の compute submission** に連結します。
高さの upload／変更矩形 readback／CPU 高さ更新／CPU サンプル比較は不要で、CPU snapshot を作成・更新しません。
最終的な GPU 高さと元の高さを GPU で比較し、変更フラグを既存の4-byte validation status に含めます。
変更がなければ既存の描画・物理世代を保持します。この no-op 判定にも GPU 生成処理は実行しますが、新しい地形を適用しません。
最終 status は非同期に取得し、背景生成の明示的な CPU fence 待機はありません。
初期化済み GPU backend と適用済み GPU 高さが必要です。CPU ブラシは廃止しました。
GPU エラー時は以前の地形を保持します。

GPU Terrain の `beginSculptStroke()`／`finishSculptStroke()` は CPU snapshot が未取得でも使用できます。
Game view のブラシ位置決め・表示は引き続き**明示的な CPU raycast query** です。
この query は現在の CPU snapshot を非同期に要求し、未準備中はヒットを返しません。
Viewport picking 自体の GPU 化はこの編集アルゴリズムの移行に含めません。
保存、CPU query、PhysX、`getModel()` は既存の明示的 CPU snapshot 境界です。
未使用だった Noise／Flat の同期互換 wrapper と CPU 結果取得用 Sculpt API は廃止しました。
Sculpt 専用の高さ upload／矩形 readback buffer と計測分類も削除し、通常の GPU 編集経路のみを維持します。

描画の適用が完了するまでは以前の地形を維持します。新世代の適用後、CPU query と PhysX は各々の
完了済み snapshot を使い、保存は現在の描画世代を待ちます。
GPUメッシュが存在する場合は旧バッファを新しいバッファへコピーし、変化した高さと法線に影響する
**stamp の保守的な外接矩形と周囲1サンプル**の頂点だけをGPUで再計算します。
実際の変更矩形を CPU に読み戻すための縮小処理は行いません。旧バッファは変更しません。チャンクbounds・LOD indexと
植生は全体を再生成します。TerrainCollider がある場合は、
同じ保守的な外接矩形に接するチャンクを物理用 snapshot task で再調理し、その他の衝突データを再利用します。
実際には変化していないチャンクがこの矩形に含まれる場合もありますが、変化したチャンクを取りこぼしません。
チャンク境界上のサンプルを変更した場合は、境界を共有するすべてのチャンクを再調理します。
処理中は **Escape** で未適用ストロークを破棄できます。Brush 設定と Sculpt Mode はエディター状態であり、
Scene/Prefabには保存されません。確定した高さサンプルは既存 Terrain payload に保存されます。
この段階ではストローク単位のUndo/Redo、ドラッグ中の地形メッシュプレビューはありません。
