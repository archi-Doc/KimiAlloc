# 案4改（C案）：単一リストキャッシュと束統合型の中央 Slab

**状態**　実装前の設計案（2026-12-16）。[案4（THREAD_CACHE.md）](THREAD_CACHE.md)の単純化・高速化案であり、単独で実装できるよう差分と全体の手順を記述する。
本案単体の C 試作および LLVM IR による実測はまだない（[案4](THREAD_CACHE.md)および[その §9](THREAD_CACHE.md#次の改善束の置き場)の実測値を根拠とし、本案の組み合わせ効果は未測定の見積もりとして区別する）。
公開契約、サイズ分類、スピンロック、大規模 Run、中規模、スレッドの識別、測定条件は [共通設計](MT_COMMON.md) に従う。

## 1. 目的と案4からの変更

[案4](THREAD_CACHE.md)は 4 候補の中で最も多くの条件を満たすが、次の 2 つの課題を抱えている。

1. **コード量と状態の多さ**　試作は 4 候補で最も長い。さらに、案4 が不合格となった 2 条件（64 B の `pc` と `burst 1000×100` H M）を通すために [§9 の「束の置き場」](THREAD_CACHE.md#次の改善束の置き場)を別配列として足すと、試作が約 560 文字増え、静的領域 +22 KiB、ロック 1 種類、不変条件 1 種類が追加される。
2. **通常経路と中央往復の無駄**　`kimi_free` の通常経路が毎回 `4096 / 幅` の除算を行い、`Record`（576 B）と終了スレッドの保持ブロック（1 識別子最大 `2N` 個 = 878 個）が大きい。また、自シャードが満杯のときの無駄なロック取得や、借用時の他シャード走査によるキャッシュライン無効化がある。

本案は、**スレッドごとの予備束 `spare` を廃止して中央 `central[16][22]` の未使用パディング内に束スタック（最大 4 束）として統合**し、合わせて通常経路と `fetchFrom`・`giveBack` の冗長な処理を取り除く。これにより、**案4（置き場なし）よりコードを短く保ったまま、置き場あり以上の性能と保持量の削減を狙う。**

| 変更点 | [案4（THREAD_CACHE.md）](THREAD_CACHE.md) | 本案（C案） | 単純化（コード削減）と性能向上の効果 |
|---|---|---|---|
| 束の緩衝場所 | スレッドごとに `active` と `spare` の 2 本（最大 `2N` 個）。§9 で別配列 `depot[16][22]` を追加予定 | スレッドは **`head` 1 本のみ（最大 `N` 個）**。`central[16][22]` の既存 48 B パディング内に `list[4]` を統合 | `Mag` 構造体と `spare` の持ち替え・不変条件を削除。**追加ロック 0・追加静的領域 0 B** で `pc` と `burst` の Slab 分解を省く。`fetchFrom` 先頭で取り出すため、§9 と異なり**他シャードからの借用（`TRY`）や OS 失敗時の回収（`WAIT`）でも束を使える**。254 識別子時の未返却ブロック上限も **約 37% 減る** |
| キャッシュの個数管理 | `count`（`0 ～ N`）を持ち、毎回の解放で `count < floor(4096 / 幅)` を計算 | **残り枠数 `room`（`N ～ 0`）** を持ち、解放時は **`room != 0`** だけを判定 | **毎回の `kimi_free` 通常経路から除算命令（`div`）をなくす。** `Record` も 576 B から **256 B** に半減し、通常経路が触る範囲が 9 キャッシュラインから約 3.1 ラインに縮む |
| `giveBack` の構造 | 768 B の `run[32]` 配列へ分解し、全スロット一致（`count == C`）の特例と `dead` リストを経て返却 | **ページ単位の 1 ループ**でロック外走査→ロック内返却→ロック外 `givePage` を行う。全スロット特例を廃止 | `giveBack` のコードを約 45% 削減し、スタックフレーム 768 B と「`used` を収容数のまま返す」例外的な不変条件・順序証明をなくす。連続ページの解放では配列への書き戻しも減る |
| 未使用枠の切り出し | `central` ロックの中で 1 個ずつ `bump + w <= 4096` を判定してリンクを書く。`takePage` はページ番号を引数で返す | ロック内は `k = min(N - n, C - used - n)` で `bump` を一括更新し、**リンク書き込みはロックの外**で行う | 新規ページの初回書き込みページフォールトと最大 32 個のメモリ書き込みをロック外へ出し、ロック保持時間を縮める。ページ番号は初回切り出し時に 1 回だけ書く |
| 補充と借用の走査 | `fetch`・`borrow`・`fetchFrom`・`refill` の 4 関数。毎回 `q + 1` から順に 15 シャードを走査し、自シャード満杯時も毎回ロックを取る | `fetch` を `refill` に統合。空きヒント `HAS(q, c)` で自シャード満杯時の空ロックを省き、前回借りた **`donor`** から走査する | `got` の 3 段引き回しを廃止。`burst 1000×100` H M や `threads20k` で、他コアが使用中のシャードのキャッシュラインを毎回覗いて無効化する現象を抑える |

### 試作コード量の比較（見積もり）

[共通設計 §8](MT_COMMON.md#ソースの量)と同じ基準（コメントと空白を除いた C 試作の文字数）で小規模＋ページ管理本体を比べると、第 4 回レビュー反映後の案4 が 5,023 文字、§9 の置き場追加版が 5,556 文字であるのに対し、本案の同等試作は **4,921 文字**（置き場なし比 **−102 文字**、置き場あり比 **−635 文字**）となる。

## 2. データ

### 識別子ごとの記録（`Record`、256 B）

構造体の配列ではなく配列の構造（SoA）で並べ、通常経路が触る `head` と `room` を先頭近くに集める。

| オフセット | 型 | 内容 | 初期値 |
|---:|---|---|---|
| 0, 8 | u64, ptr | `key`、`next`（[共通設計 §7](MT_COMMON.md#7-スレッドの識別案3案4)） | 識別子、バケット先頭 |
| 16 ～ 191 | ptr × 22 | `head[22]`。スレッド専用の空きリスト先頭（0 ～ `N` 個） | すべて null |
| 192 ～ 213 | u8 × 22 | `room[22]`。`head[c]` にあと何個積めるか（`N[c] - 個数`、0 ～ `N`） | 各クラスの `N[c]` |
| 214 | u8 | `shard`。この識別子の開始シャード番号（`hash(key) >> 28`、0 ～ 15） | 計算値 |
| 215 | u8 | `donor`。直近の借用で成功したシャード番号（0 ～ 15） | `(shard + 1) & 15` |
| 216 ～ 255 | u8 × 40 | 埋め草。256 B（64 B × 4）に揃え、隣の記録との偽共有を防ぐ | 0 |

- **公開前の初期化**　取得したページはゼロとは限らないため、`head` をすべて null、`room` をすべて `N[c]`、`shard` と `donor` を設定してからバケットへ CAS（release）で公開する。
- 64 KiB の記録用チャンクに端数なくちょうど **256 個**収まる（案4 の 576 B では 113 個＋端数 512 B）。

### 中央（`central[16][22]`、1 要素 64 B）

案4 の 48 B の埋め草のうち 36 B を使い、ロックと静的サイズ（22 KiB）を増やさずに満杯の束を最大 4 本預かる。

| オフセット | 型 | 内容 | 初期値 |
|---:|---|---|---|
| 0 | i32 | `lock` | 0 |
| 4 | u32 | `batches`。預かっている束の数（0 ～ 4） | 0 |
| 8 | ptr | `ready`。空きスロットがある Slab の双方向リスト先頭 | null |
| 16 ～ 47 | ptr × 4 | `list[4]`。ちょうど `N[c]` 個つながった束の先頭ポインター | すべて null |
| 48 ～ 63 | u8 × 16 | 埋め草（64 B 境界） | － |

- `list` への出し入れは、束の中のブロックを一切たどらず、先頭ポインター 1 語の読み書きだけで終える。したがって預けるときも取り出すときも、束のキャッシュラインに触れない。
- ページ群 `group[16]`（1 要素 64 B、`SPARES = 4`）は [共通設計 §6](MT_COMMON.md#ページ群) と同じである。ただし `takePage` は初回切り出し時（`fresh++`）にだけページのオフセット 1 へページ番号を書き、呼び出し側への番号返却を省く（返却済みページのリンクはオフセット 8 に置くため、再利用しても番号は壊れない）。

### Slab ヘッダー（32 B）と束の大きさ `N[c]`

Slab ヘッダーの配置と `N[c] = min(floor(4096 / W[c]), 32)`（4 ～ 32 個）は [案4 §2](THREAD_CACHE.md#slab-ヘッダー32-b) と同じである。
ビルド時にクラス幅 `W[22]` から収容数 `C[22]` と束の大きさ `N[22]` を定数表として導出し、実行時の除算を行わない。

## 3. 確保と解放

### 通常経路とキャッシュの補充・排出

```text
allocSmall(n):
    c = classOf[(n + 15) >> 4]
    r = record()
    if r != null and (p = r.head[c]) != null:
        r.head[c] = p.next;  r.room[c] += 1;  return p
    return refill(r, c)                                     // noinline

freeSmall(p):
    c = ページ先頭のタグ − 1
    r = record()
    if r != null and r.room[c] != 0:
        p.next = r.head[c];  r.head[c] = p;  r.room[c] -= 1;  return -1
    return spill(r, c, p)                                   // noinline
```

```text
refill(r, c):
    r がなければ作る。作れなければ null を返す
    q = r.shard
    if (load_monotonic(group[q].regions) == 0 or HAS(q, c)) and (p = fetchFrom(r, q, c, OWN)) != null: return p
    if (p = borrow(r, c, TRY)) != null: return p
    if (p = fetchFrom(r, q, c, GROW)) != null: return p
    return borrow(r, c, WAIT)

spill(r, c, p):
    p.next = null
    if r == null and (r = newRecord()) == null:
        return giveBack(c, p)                               // 1 個だけを直接 Slab に戻す
    old = r.head[c]
    r.head[c] = p;  r.room[c] = N[c] - 1
    if old == null: return -1                               // newRecord 直後の初回解放
    q = (old のページ).shard
    if load_monotonic(central[q][c].batches) < 4:
        lock(central[q][c].lock)
        if central[q][c].batches < 4:
            central[q][c].list[central[q][c].batches] = old
            store_monotonic(central[q][c].batches, central[q][c].batches + 1)
            unlock(central[q][c].lock)
            return -1
        unlock(central[q][c].lock)
    return giveBack(c, old)
```

ここで `HAS(q, c)` は、ロックを取らずに空きがあるかを見る monotonic ロードの論理和である。

```text
HAS(q, c) = load_monotonic(central[q][c].batches) != 0
         or load_monotonic(central[q][c].ready)   != null
         or load_monotonic(group[q].usable)       != null
         or load_monotonic(group[q].spare)        != null
```

**境界での往復**
- `0 ↔ 1` 個の往復（`reuse24`、`nest`、`mixed`）では、初回の `refill` 後に `room` が `1 ↔ 0` を行き来し、中央へは一度も行かない。
- `N ↔ N + 1` 個の往復でも、`spill` が `N` 個の束を中央の `list` に預けた直後は `head` に 1 個（`room = N - 1`）が残るため、続く 1 個の確保・解放は `head` の `1 ↔ 0` 個（`room` は `N - 1 ↔ N`）で完結し、ロックを取らない。振幅 2 以上で `N` の倍数をまたぐ往復でも、4 束までは `central[q][c].list` のポインター 1 個の出し入れ（ロック内 2 命令）だけで吸収し、Slab の分解・再切り出しは起きない。

### 中央からの取得と借用

`how` の 4 値（`OWN`、`TRY`、`GROW`、`WAIT`）の意味は [共通設計 §6](MT_COMMON.md#手順) と同じである。

```text
borrow(r, c, how):
    for i = 0 .. 15:
        t = (r.donor + i) & 15
        if how == TRY and (t == r.shard or not HAS(t, c)): continue
        if (p = fetchFrom(r, t, c, how)) != null:
            r.donor = t
            return p
    return null

fetchFrom(r, q, c, how):
    how == TRY なら central[q][c].lock を 1 回だけ試し、取れなければ null。ほかは lock
    if central[q][c].batches != 0:
        b = central[q][c].batches - 1
        store_monotonic(central[q][c].batches, b)
        l = central[q][c].list[b]
        unlock(central[q][c].lock)
        r.head[c] = l.next;  r.room[c] = 1
        return l
    s = central[q][c].ready
    if s == null:
        s = takePage(q, how)
        if s == null: unlock(central[q][c].lock);  return null
        s.tag = c + 1;  s.shard = q;  s.used = 0;  s.bump = 32;  s.free = null
        ready の先頭に s を加える
    n = 0;  l = null
    while n < N[c] and s.free != null:
        p = pop(s.free);  p.next = l;  l = p;  n += 1
    rem = C[c] - s.used - n
    k = min(N[c] - n, rem)                                  // 未使用枠から切り出す個数
    base = s + s.bump;  s.bump += k × W[c]
    s.used += n + k
    if s.used == C[c]: ready から s を外す
    unlock(central[q][c].lock)
    for j = 0 .. k - 1:                                     // ロックの外でリンクをつなぐ
        p = base + j × W[c];  p.next = l;  l = p
    r.head[c] = l.next;  r.room[c] = N[c] - (n + k) + 1
    return l
```

- **自シャード満杯時の空ロック回避**　`group[q].regions > 0` で `HAS(q, c)` が偽のとき、`OWN` は必ず失敗するためロックを取らずに `borrow(TRY)` へ進む。万一 `spare` から `usable` への移動と重なって `HAS(q, c)` が偽に見えても、直後の `GROW` がロック内で再確認するため、無駄な OS 取得は起きない。
- **`donor` によるコヒーレンシ負荷の抑制**　`burst 1000×100` H M のように空きが特定のシャード（主スレッドのシャード）に偏る負荷では、2 回目以降の `borrow(TRY)` が `i = 0`（`t = r.donor`）で直ちに当たる。ほかの稼働中ワーカースレッドが保持するシャードのキャッシュラインを毎回読んで Modified 状態を崩すことがない。
- **OS 失敗時の完全走査（`WAIT`）**　`WAIT` では `HAS` ヒントを使わず、`t == r.shard` を含む全 16 シャードをロック下で調べる。`fetchFrom` の先頭が `batches` を見るため、`list` に預けられた束も漏れなく回収される。

### Slab への返却（`giveBack`）

`list`（4 束）があふれたとき、または記録が作れなかったときの 1 個の解放だけで呼ばれる。

```text
giveBack(c, l):
    e = -1
    while l != null:
        s = l のページ;  q = s.shard
        h = l;  t = l;  n = 1
        while (l = t.next) != null and (l のページ) == s:   // ロックの外で同一ページ区間をまとめる
            t = l;  n += 1
        lock(central[q][c].lock)
        t.next = s.free;  s.free = h
        if s.used == C[c]: ready の先頭に s を加える
        s.used -= n
        dead = (s.used == 0)
        if dead: ready から s を外す
        unlock(central[q][c].lock)
        if dead:
            f = givePage(s)                                 // ロックの外でページ群へ返す
            if e == -1: e = f
    return e
```

- 連続して確保・解放される負荷（`list24`、`burst`、`pc`、`fan`）では、1 束のブロックは 1 枚（境界でも 2 枚）のページにまとまる。`run[32]` 配列へ一度書き出して読み戻す手順を省き、そのまま 1 回のロックで Slab に戻す。

## 4. 正しさ

### 不変条件

案4 の全スロット一致特例と `spare` をなくしたことで、例外のない 5 つの条件にまとまる。

1. **排他的な所在**　各スロットは、生存中、1 つの `Record.head`、1 つの `central[q][c].list`、Slab の `s.free`、Slab の未切り出し領域（`>= s.bump`）、受け渡し中の 1 スレッドの手元の、いずれかちょうど 1 か所にある。
2. **`used` と `ready` の一致**　Slab の `s.used` は、常に中央の Slab の外（生存中、`Record.head`、`central.list`、受け渡し中の手元）にあるスロット数に等しい。`central[q][c].ready` にあるのは、シャード `q`・クラス `c` の Slab のうち `0 < s.used < C[c]` を満たすもののすべてである。
3. **キャッシュと預かり束の長さ**　公開された記録について常に `0 <= r.room[c] <= N[c]` かつ `length(r.head[c]) + r.room[c] == N[c]` が成り立つ。`central[q][c].list[0 .. batches - 1]` にある束は、どれも長さがちょうど `N[c]` である。
4. **未切り出し枠数 `rem` の安全性**　`fetchFrom` の開始時点で `s.used + length(s.free) + 未切り出し数 == C[c]` である。`s.free` から `n` 個（`0 <= n <= length(s.free)`）取り出した直後は常に `s.used + n <= C[c]` なので、`rem = C[c] - s.used - n` は決して負にならない。`n == N[c]` なら `k = min(0, rem) = 0` であり、`n < N[c]` ならループ終了条件より `s.free == null`（すなわち `n == 元の length(s.free)`）なので、`rem` は実際の未切り出し数に正確に一致し、`s.bump + k × W[c] <= 4096` が保証される。
5. **所有者と不変フィールド**　Slab の `tag`・`pageIndex`・`shard` は Slab として使われる間変わらず、`pageIndex` はページ転用後も変わらない。`Record` に触れるのはその識別子を持つスレッドだけである。

### ページ返却後の非接触・メモリ順序・デッドロック

- **返却後のページに触れない理由**　`givePage(s)` を呼ぶのは `giveBack` で `s.used == 0` を確かめ、同じロック区間で `ready` から外したスレッドだけである（特例経路はない）。`s.used == 0` の時点では生存中もキャッシュ中も `central.list` 中のブロックも存在しないため、ロックを放した後に `s` へ到達できるスレッドは他にない。
- **ロック外切り出しの安全性**　`fetchFrom` が `s.bump` を `k × W[c]` 進め、`s.used` に `n + k` を加えてロックを放した時点で、区間 `[base, base + k × W[c])` はこのスレッドだけが持つ未公開スロットであり、他のどのスレッドからも読まれない。
- **メモリ順序**　`HAS(q, c)` と `regions` のロック外読み取りはすべて `monotonic` の atomic ロードとし、ロック内で `batches`・`ready`・`usable`・`spare`・`regions` を更新する側も `monotonic` の atomic ストアにする（[共通設計 §3](MT_COMMON.md#3-ロック)）。束や Slab の中身の受け渡しは `central[q][c].lock`（acquire / release）が順序付ける。
- **デッドロックが起きない理由**　ロックの順序は `central[q][c].lock` → `group[q].lock` の順に限られる。`central` のロックを 2 つ同時に持つことはなく、`giveBack` は `central` のロックを放してから `givePage`（`group` のロック）を呼ぶ。

## 5. 保持量と断片化

### 未返却ブロック数の比較

| 場所 | [案4](THREAD_CACHE.md#残るブロック) | [案4 + §9 置き場](THREAD_CACHE.md#次の改善束の置き場) | 本案（C案） |
|---|---|---|---|
| 1 識別子（`Record`）あたり上限 | `2N` 個 / 級（計 **878 個**、約 146 KiB） | 同左（計 878 個、約 146 KiB） | **`N` 個 / 級（計 439 個、約 73 KiB）** |
| `Record` 自体の大きさ | 576 B | 576 B | **256 B** |
| 中央の束（16 シャード合計、全スレッド共有） | 0 | `64N` 個（計 28,096 個、約 4.6 MiB） | **`64N` 個（計 28,096 個、約 4.6 MiB）** |
| **Windows 254 識別子での未返却ブロック総数上限** | **223,012 個**（約 36.2 MiB） | **251,108 個**（約 40.8 MiB） | **139,602 個（約 22.8 MiB、案4 比 −37%）** |
| 静的領域（`.bss`） | 約 33 KiB | 約 55 KiB（+22 KiB） | **約 33 KiB（増加 0 B）** |

- 案4 の `spare` は終了したスレッドの `Record` の中に閉じ込められ、同じ識別子が巡回するまで他のどのスレッドからも使えず、OS 取得失敗時（OOM）にも回収できない。
- 本案ではその分を中央の `central[q][c].list[4]` に移したため、**総ブロック数が 37% 減るうえ、中央にある最大 28,096 個はどの識別子のスレッドからも `fetchFrom` / `borrow(TRY)` で即座に再利用され、OS 失敗時には `borrow(WAIT)` で回収できる。**

### Region 単位の上限

Region 単位の数え方は [案4 §5](THREAD_CACHE.md#上限) および [共通設計 §6](MT_COMMON.md#保持量の数え方) と同じである。
全解放後に各群に残る Region 数は「その群のピーク」と「その群に残ったブロック数（`Record.head` と `central.list` の合計）」の小さいほうに `SPARES`（4）を加えた数以下になる。無作為な順の解放で少数のブロックが多数の Region を止め得る性質は案4 と共通だが、終了識別子ごとに散らばるブロック数が半減するため、`threads`・`threads20k`・`threads20k×8` の保持量は案4 以下になる見込みである。
一方、1 スレッドだけが無作為解放する `scatter`（24 B）では、1 スレッド分の `N`（32 個）と 1 シャード分の `4N`（128 個）の計 160 個が残るため、案4 + §9（192 個で実測 31.1 MiB、案4 単体は 64 個で 30.1 MiB）と同程度の約 30 ～ 31 MiB（基準版 62.1 MiB の約半分）になる見込みである。

## 6. 優先順位との関係

以下のうち、本案の速度と保持量は設計からの**見積もり（未測定）**である。根拠として引用する案4 と §9 置き場ありの数値は [THREAD_CACHE.md §9](THREAD_CACHE.md#次の改善束の置き場) および [共通設計 §8](MT_COMMON.md#8-試作と測定) の C 試作実測値による。

| 目標 | 評価 |
|---|---|
| 1. マルチスレッド | 案4 が落とした `pc` 64 B（案4：2.1 ～ 2.2 倍 → §9 実測：1.75 倍）と `burst 1000×100` H M（案4：34.3 ns → §9 実測：15.7 ns）を、中央の束スタックで解決する。さらに `HAS` と `donor` と `borrow` からの束取得により、§9 で残っていた `burst 1000×100` H M の上振れ（四分位上限 48 ns）も抑える見込み。分担解放（`fan`）が 1 つのシャードに集まる限界は案4 と同じ |
| 2. コンパクトさ | 案4（置き場なし）より短く、§9（置き場あり）より約 635 文字短い。ロックの種類も静的領域も増えず、不変条件も例外なしの 5 個に減る |
| 3. 小サイズの速度 | `kimi_free` 通常経路の除算解消と `Record` の小型化（256 B）により、単一スレッドの `reuse24`・`mixed1to300`・`list24` は案4（3.8 ns / 4.2 ns / 12.9 ns）と同等以上に速くなる見込み |
| 4. 断片化 | 空ページのサイズ間転用と他シャードからの借用を維持し、さらに `central.list` の束まで他シャードから借用・OOM 回収できる |
| 5. 無駄な領域 | 識別子あたりの保持上限を半減（146 → 73 KiB、`Record` 576 → 256 B）し、多数の短命スレッド終了後の保持量を案4 より減らす見込み。群あたり `SPARES = 4` の空 Region 保持（全体最大 64 MiB）は案4 と同じ |

## 7. 合格条件

実装を測る前に、[共通設計 §9 の全条件](MT_COMMON.md#9-合格条件)に加えて次を固定する。案4 と異なり、**最初の実装で修正（revise）なしに全条件へ合格すること**を条件とする。

- `reuse24` と `mixed1to300` の時間が、それぞれ基準版の **2 倍以下**。
- `pc` 64 B・1,000 B の T=8 / T=2 比が **2 倍以下**、かつ `burst 1000×100` H M を含む全並列負荷の T=8 が基準版 T=1 の **8 倍以下**（[共通設計 §9](MT_COMMON.md#9-合格条件) の境界判定規則に従い 31 回 × 3 組とも合格）。
- `scatter` の保持が基準版以下であり、`threads`・`threads20k` の保持が案4 の実測値（25.2 MiB・42.3 MiB）+ 2 MiB を超えない。
- `threads` と `threads20k` を 10 回、`scatter` を 64 回、同一プロセスで繰り返したとき、後半の終了後の保有量が前半の最大 + 4 MiB を超えない。

## 8. 追加する検証

公開 API と差し替えたページ関数だけで観測する。

- **束と中央置き場の境界**　全 22 クラスで 0、1、`N`、`N + 1`、`5N`、`5N + 1` 個の確保・解放を往復する（`head` 1 本＋中央 4 束なので、空の状態から `5N + 1` 個目の解放で初めて `giveBack` に届く）。毎回新しいプロセスで `510 × C[c]` 回以上繰り返し、非重複・内容保持・保有量非増加を確かめる。
- **預けた束の他シャード借用と OOM 回収**　スレッド A（シャード `q_A`）が `5N` 個を確保・全解放して `central[q_A][c].list` に 4 束を預けた後、OS 取得を失敗させた状態で別シャードのスレッド B が `4N` 個を確保でき（`WAIT` 回収）、通常状態でも新規 Region を増やさずに借用できる（`TRY` 借用）ことを確かめる。
- **`donor` の追従**　空きを持つシャードが順に替わる 32 本の短命スレッド列（各 1 ～ 1,000 B × 20,000 個）を実行し、最終保有量が 64 MiB 以下に収まることを確かめる。
- **`giveBack` の混在と返却失敗**　複数ページ・複数シャードにまたがるブロック列、満杯からの復帰、空ページの発生、および `__kimi_release_pages` の失敗注入時に残りのブロックが正しく戻り最初のエラーコードが返ることを確かめる。
- **非ゼロページの初期値と並行 OOM**　`__kimi_pages` が返す領域を `0xA5` で埋めた状態で全試験と [案4 §8 の並行 OS 失敗試験](THREAD_CACHE.md#8-追加する検証)（数千回）に合格することを確かめる。

## 9. 採用しなかった案

| 案 | 理由 | 再検討の条件 |
|---|---|---|
| スレッドの `spare` を残したまま中央にも 4 束置く | 254 識別子での未返却ブロック上限が 25 万個（約 40.8 MiB）に膨らみ、`Record` も 576 B のままになる。中央の `list[4]` が同じ往復緩衝を担うため二重持ちになる | 単一スレッドで `N` 個ちょうどの境界をまたぐ振幅 2 以上の往復が実負荷で支配的になり、`central` ロック 1 回が問題になった場合 |
| 束の置き場を別配列 `depot[16][22]` と別ロックに分ける | 静的領域 +22 KiB とコード約 635 文字が増え、ロック順序と OOM 走査の対象が増える。`central[q][c]` の中で処理しても束の出し入れは 2 命令で、`Slab` 操作と重ならない限り競合時間は変わらない | `giveBack` と `fetchFrom` の競合が実測で `pc` を 2 倍超に押し上げた場合 |
| `giveBack` に `run[32]` 配列と全スロット一致（`count == C`）の特例を残す | `C > 32` のクラス（16 ～ 96 B）では全スロット一致は決して起きず、`fan`（奇数個）でも当たらない割に不変条件と順序証明に例外を作る。連続解放ではページ単位ループだけで同じ 1 回ロックになる | 同一シャード内の別々のページに散らばったブロックを多スレッドが同時に大量解放する実負荷で、`central` ロック取得回数がボトルネックと確認された場合 |
| 確保用リストと解放用リストをスレッド内で 2 本に分ける | 確保側の `room++` を省けるが、`reuse24`（`0 ↔ 1` 往復）で毎回 32 個を巡回して直前ポインターの L1 局所性を失い、32 回ごとに `refill` 呼び出しが入る | なし |
