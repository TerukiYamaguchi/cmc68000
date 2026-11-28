# SingleStepTests 68000 v1 による検証

SingleStepTests/680x0 の 68000 v1 テストで、68000 モデルの命令実装を1命令単位で検証する（Issue #1）。
段階 1（レジスタ・SR・PC・プリフェッチキュー・RAM の比較）と段階 2（サイクル数 `length` の比較）を
実装している。2つは独立に判定する。バスアクセス（`transactions`）は読み飛ばす（段階 3 で扱う）。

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
  - `length` は DTACK 即応答（ウェイトなし）での総サイクル数で、例外処理を含む。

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
- サイクル数: `mc68k_execute()` の戻り値を `length` と比べる。バスのウェイトは返さない
  （`access_timing` を登録しない）ので、戻り値は命令と例外処理のサイクル数だけになる。
- 状態の比較: `d0-7`、`a0-6`、`sr`、`pc`、SP（実行後の S ビットで A7 と退避側を振り分ける）、
  `prefetch` とキューの状態（`prefetch_count == 2`、`prefetch_pc == pc`、保留フォルトなし）、
  `final.ram` の各バイト、`final.ram` に無いアドレスへの書込み（`unexpected-write`）、
  `exec_state == CPU_NORMAL`。
- メモリ: 16MB 配列を 24 bit でマスクして使う。ページ表は登録しない。
- 未定義フラグ: PRM で未定義の CCR ビット（ABCD/SBCD/NBCD の N・V、CHK の N・Z・V・C、
  DIVS/DIVU の N・Z・V）だけが違う不一致は `undefined-flags-only` として別に数える。
  判定は緩めない（不合格のまま）。

## 判定（回帰検出）

既知の不合格テストの一覧（操作ごとのファイル内位置、範囲表記）を、検査の種類ごとに持つ。

- 状態: `tests/data/cpu/singlestep_68000_baseline.csv`（`--baseline`）
- サイクル数: `tests/data/cpu/singlestep_68000_cycle_baseline.csv`（`--cycle-baseline`）

ctest は、どちらかの一覧に無いテストがその検査で不合格になると失敗する（`NEW-FAIL(state)`、
`NEW-FAIL(cycles)`）。一覧にあるテストが合格するようになった場合は `fixed` を表示し、成功の
まま終わる。不具合を直したら一覧を作り直してコミットする。

```sh
build/tests/diff/test_singlestep_68000 --data singlestep-data/68000/v1 --report --details 0 \
    --write-baseline tests/data/cpu/singlestep_68000_baseline.csv \
    --write-cycle-baseline tests/data/cpu/singlestep_68000_cycle_baseline.csv
```

## 段階 1 の結果（2026-11-29 時点）

合格 775,268 / 1,000,060（77.52%）。全件合格の操作は 52、不合格のある操作は 72。不合格は 224,792 件。

### 状態の不一致の分類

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

## 段階 2 の結果（2026-11-29 時点）

サイクル数の合格 813,412 / 1,000,060（81.34%）。不合格は 186,648 件で、そのうち状態は一致して
サイクル数だけが違うものが 28,653 件、状態も違うものが 157,995 件。

### サイクル数の不一致の分類

差は cmc68000 − 上流。判断の「不具合候補」は、上流の値が UM の命令タイミング表の一般的な値と
一致するもの。UM の表との照合は未実施なので、修正前に一次資料で確かめる。

| 記号 | 分類 | 件数 | 例（cmc68000 / 上流） | 判断 |
|---|---|---:|---|---|
| C1 | アドレスエラーの例外処理 | 153,332 | 差は +4、+8、+2、−2 など一定しない | 要確認（状態の T3+Q3 等と同じテスト） |
| C2 | DIVU/DIVS の所要時間がオペランドに依存しない | 4,663 + 5,283 | `DIVU D4, D1`: 140 / 124 | cmc68000 の近似（最大値の固定） |
| C3 | CMP/CMPA/CMPI のメモリオペランドで EA 時間が足りない | 12,799 | `CMP.b (d16, A7), D6`: 8 / 12、`CMPA.l (A3)+, A1`: 10 / 14 | 不具合候補 |
| C4 | TAS（メモリ）が 4 多い | 6,828 | `TAS (A2)`: 18 / 14 | 不具合候補 |
| C5 | BSET/BCHG/BCLR Dn,Dn と #,Dn がビット番号に依存しない | 1,908 | `BSET D4, D2`: 8 / 6 | 要確認（UM は最大値を示す） |
| C6 | ADDQ.w #,An が 4 少ない（SUBQ.w は一致） | 407 | `ADDQ.w #, A2`: 4 / 8 | 不具合候補 |
| C7 | ADDQ.l/SUBQ.l #,An が 2 多い | 731 | `ADDQ.l #, A4`: 8 / 6 | 要確認 |
| C8 | CHK の trap | 484 | `CHK D4, D7`: 40 / 38 | 要確認 |
| C9 | BTST Dn,#imm が 2 少ない | 138 | `BTST D3, #`: 8 / 10 | 要確認 |
| C10 | ANDI.l #,Dn が 2 少ない | 75 | `ANDI.l #, D0`: 14 / 16 | 要確認 |

- C2 の 4,663 件は状態も違う（未定義フラグ T2 と重なる）テスト、5,283 件は状態が一致するテスト。
  上流の値は被除数・除数で変わり、cmc68000 は常に同じ値（DIVU は 140）を返す。
- C1 の差の内訳: +4（46,135 件）、+8（32,988）、+2（30,443）、−2（25,822）、その他。
- 状態が一致してサイクル数だけが違う 28,653 件は C2〜C10 のいずれかに入る。

## 履歴

- 2026-11-29: 段階 1 を追加（Issue #1）。
- 2026-11-29: 段階 2（サイクル数）を追加。
