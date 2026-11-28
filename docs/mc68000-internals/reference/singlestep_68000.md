# SingleStepTests 68000 v1 による検証

SingleStepTests/680x0 の 68000 v1 テストで、68000 モデルの命令実装を1命令単位で検証する（Issue #1）。
現在は段階 1（レジスタ・SR・PC・プリフェッチキュー・RAM の比較）だけを実装している。サイクル数
（`length`）とバスアクセス（`transactions`）は読み飛ばす。

## データ

- 上流: `SingleStepTests/680x0` のコミット `e0d5ece9670205cc84a0101081837deb446f86a3`、`68000/v1/`。
  124 ファイル（gz 合計約 245MB）、各 8,065 件、計 1,000,060 件。
- リポジトリには入れない（ライセンス未確認・大容量）。`scripts/fetch_singlestep.sh` が既定で
  `singlestep-data/`（`.gitignore` 済み）へ取得し、`scripts/singlestep_68000_v1.sha256` と照合する。
  manifest は上流 tree の git blob ハッシュと一致を確認したうえで作成した。
- データの意味（実データで確認）:
  - `pc` は命令先頭（`prefetch[0]` の位置）。次にフェッチする語は `pc+4`。
  - `usp`・`ssp` は両スタックポインタの値。使用中の側は A7。
  - `initial.ram` は `pc`・`pc+2` の語を含まない（プリフェッチキューにだけある）。

## 実行

```sh
scripts/fetch_singlestep.sh
cmake -S . -B build -DCMC_SINGLESTEP_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure -R '^test_singlestep_68000$'

# 判定せずに全件を報告する（操作ごとの合格率と不一致の詳細）
build/tests/diff/test_singlestep_68000 --data singlestep-data/68000/v1 --report --details 5
# 1 操作だけ
build/tests/diff/test_singlestep_68000 --data singlestep-data/68000/v1 --report --only ASR.b
```

全件の実行は Release で約 3 秒。コアはアドレスエラーのたびに `ADDR ERR` を stderr へ直接出すため、
報告を読むときは stderr を捨てるとよい（`2>/dev/null`）。

## ハーネスの仕組み

`tests/diff/singlestep_68000.c`。JSON は `tests/diff/singlestep_json.c` の専用最小パーサで読む。

- 注入: テストごとに `mc68k_reset()` の後、`cpu_internal.h` のフィールドへ直接書く。
  `cpu->pc = prefetch_pc = pc`、`prefetch_next_pc = pc+4`、`prefetch_words = prefetch`、
  `prefetch_count = 2`、`prefetch_primed = true`。A7 は S ビットに応じて `ssp` か `usp`。
- 実行: `mc68k_execute(cpu, 1)` を1回（1 呼出し = 1 ステップ。アドレスエラーも同じ呼出しで
  ディスパッチまで終わる）。
- 比較: `d0-7`、`a0-6`、`sr`、`pc`、SP（実行後の S ビットで A7 と退避側を振り分ける）、
  `prefetch` とキューの状態（`prefetch_count == 2`、`prefetch_pc == pc`、保留フォルトなし）、
  `final.ram` の各バイト、`final.ram` に無いアドレスへの書込み（`unexpected-write`）、
  `exec_state == CPU_NORMAL`。
- メモリ: 16MB 配列を 24 bit でマスクして使う。ページ表は登録しない。
- 未定義フラグ: PRM で未定義の CCR ビット（ABCD/SBCD/NBCD の N・V、CHK の N・Z・V・C、
  DIVS/DIVU の N・Z・V）だけが違う不一致は `undefined-flags-only` として別に数える。
  判定は緩めない（不合格のまま）。

## 判定（回帰検出）

`tests/data/cpu/singlestep_68000_baseline.csv` は既知の不合格テストの一覧（操作ごとのファイル内
位置、範囲表記）。ctest は、一覧に無いテストが不合格になると失敗する（`NEW-FAIL`）。一覧にある
テストが合格するようになった場合は `fixed` を表示し、成功のまま終わる。不具合を直したら
一覧を作り直してコミットする。

```sh
build/tests/diff/test_singlestep_68000 --data singlestep-data/68000/v1 --report --details 0 \
    --write-baseline tests/data/cpu/singlestep_68000_baseline.csv
```

## 結果（2026-11-29 時点）

合格 775,268 / 1,000,060（77.52%）。全件合格の操作は 52、不合格のある操作は 72。不合格は 224,792 件。

### 不一致の分類

1 件が複数の原因に当てはまる場合は、上から最初に当てはまる分類に数えた。分類は報告を読んで
機械的に振り分けたもので、件数は概数として扱う。

| 記号 | 分類 | 件数 | 主な操作 | 判断 |
|---|---|---:|---|---|
| T1 | 上流データの異常 | 1 | ASL.b #1582 | テスト側 |
| T2 | PRM 上の未定義フラグだけが違う | 16,316 | NBCD, DIVS, ABCD, SBCD, DIVU, CHK | テスト側 |
| T3 | アドレスエラーのフレーム: 先頭語の上位ビットだけ | 22 | MOVE.w | テスト側（要出典確認） |
| T3+Q3 | アドレスエラーのフレーム: 先頭語の上位ビットと保存 PC | 155,678 | .w/.l の全操作、JMP, RTS, RTR, BSR, Bcc, DBcc | 要確認 |
| B1 | SR の未実装ビットが残る | 27,317 | ORItoSR, EORItoSR, MOVEtoSR, RTE | cmc68000 の不具合 |
| B2 | アドレスエラーのフレーム位置 | 4,758 | JSR, ADDX/SUBX の -(A7) | cmc68000 の不具合候補 |
| B3 | MOVE の書込みアドレスエラーでフラグが未更新 | 3,608 | MOVE.l, MOVE.w | cmc68000 の不具合候補 |
| Q1 | ASR のシフト数 ≥ 幅での X・C | 3,736 | ASR.b/.w/.l | 要確認 |
| Q2 | アドレスエラー時のプリデクリメント途中の An | 9,047 | ADDX/SUBX .w/.l, MOVEM | 要確認 |
| Q4 | バイトの -(Ax),-(Ay)（同じレジスタを含む）の結果 | 1,741 | ABCD, SBCD, ADDX.b, SUBX.b | 要確認 |
| Z | その他（上記の組合せ、BCD の不正桁など） | 2,568 | ADDX/SUBX, ABCD, MOVE | 未分類 |

各分類の詳細:

- **T1**: `e502 [ASL.b Q, D2] 1583`。バイト操作なのに期待値で D2 の上位 24 bit が変わっている。
  上流データの誤りと判断した。
- **T2**: 例 `cd0d [ABCD -(A5), -(A6)] 1` で V だけが違う。CHK は trap で積んだ SR の未定義フラグの
  違いを含む（3,732 件）。
- **T3**: 68000 のグループ 0 フレームの先頭語は、下位 5 bit（R/W、I/N、FC）だけが規定される。
  上流は上位 11 bit に命令語（IR）の上位ビットを入れ、cmc68000 は 0 を入れる。実機の挙動に
  合わせるかは別途判断する。PRM/UM での扱いの出典は未確認。
- **Q3**: 保存 PC が上流より 2 大きい（例 `5ca0 [ADD.l Q, -(A0)] 1`）。分岐先が奇数の場合
  （Bcc、BSR、JMP、RTS など）は値の差が一定でなく、先頭語の I/N ビットも違う。UM は保存 PC を
  「命令先頭から 2〜10 バイト先」としか規定しないため、どちらが実機どおりかは一次資料で確かめる。
- **B1**: RTE のアドレスエラーと重なる 3,818 件を含む。68000 の SR で実装されているのは T、S、I2-0、X、N、Z、V、C だけで、その他のビットは
  常に 0 と読める。cmc68000 は `ORI/EORI/MOVE to SR` と RTE で未実装ビットを残す
  （例 `0a7c [EORItoSR #] 1`: sr=279E、期待 271E）。
- **B2**: JSR はジャンプ先の取得がアドレスエラーになる前に戻り番地を積んでいる（SSP が 4 少ない）。
  ADDX/SUBX の `-(A7)` も、フレームの位置が上流と違う。
- **B3**: MOVE の書込みがアドレスエラーになったとき、上流は CCR をすでに更新しており、cmc68000 は
  更新しない（例 `2784 [MOVE.l D4, (d8, A3, Xn)] 1`）。
- **Q1**: 例 `ea23 [ASR.b D5, D3] 8`（シフト数 12、負の値）。上流は X=C=0、cmc68000 は X=C=1
  （最後に押し出したビット = 符号ビット）。PRM の記述と上流のどちらが実機どおりか要確認。
- **Q2**: 例 `db8a [ADDX.l -(A2), -(A5)] 7`。アドレスエラーになったときの An が上流と 2 違う。
  MOVEM の `-(An)` も同様。
- **Q4**: 同じレジスタを両方に使う `ABCD -(A5),-(A5)` などで、メモリの結果が違う。

## 履歴

- 2026-11-29: 段階 1 を追加（Issue #1）。
