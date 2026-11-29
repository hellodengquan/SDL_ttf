# 双向招牌里的缺字回退：字节归簇与字形落位

本文只讨论一个可复现的短例：基线字体 `.SF Hebrew`（有希伯来字形，无汉
字），回退字体 `Hiragino Sans GB`（有汉字，无希伯来字形），混排词

```
ש 你 好 ל ו ם
```

对应字节（UTF-8，共 14 字节）：

| 字节区间 | 内容 | 码位 | 基线字体 | 回退字体 |
|---|---|---|---|---|
| 0..2  | `D7 A9`       | U+05E9 ש | 有 | 无 |
| 2..5  | `E4 BD A0`    | U+4F60 你 | **无** | 有 |
| 5..8  | `E5 A5 BD`    | U+597D 好 | **无** | 有 |
| 8..10 | `D7 9C`       | U+05DC ל | 有 | 无 |
| 10..12| `D7 95`       | U+05D5 ו | 有 | 无 |
| 12..14| `D7 9D`       | U+05DD ם | 有 | 无 |

结论先行：

- 被回退字体替换的字节恰好是 **2..8** 这 6 个字节（U+4F60、U+597D）；回退
  替换是按“字形槽位 → 字节区间”换算的，替换单位不是字符，而是**连续
  `glyph index == 0` 的字形槽**。
- 同一串字节，`TTF_DIRECTION_INVALID / RTL / LTR` 三种设置下，**第一字节
  的 ש 与最后一字节的 ם 落在招牌的左右两端会互换**；而汉字岛内部是“你左好
  右”还是“你好左右颠倒”，取决于这次 shaping 收到的方向，而不是 Unicode
  双向算法。
- `INVALID` 与显式 `RTL` 下**整段希伯来部分的位置逐像素相同**，唯一差异是汉字
  岛内部两个字的先后（整体跨度 67..162 vs 69..161，几乎同宽）。原因是回退
  片段会被**当作独立文本重新 shaping**：INVALID 时片段只剩汉字，HarfBuzz 按
  Hani 猜成 LTR；显式 RTL 时片段用同一个 RTL。这就是“库自行双向”和“接收
  方向”可以用绘制位置分开的地方。
- 库**接收**的只是一个整段的 `TTF_Direction`，它在 `hb_buffer_set_direction`
  里一次性作用于整行；库**自己会做**的双向处理只有 HarfBuzz 的“按首个强字
  符猜基准方向”和“脚本原生方向冲突时反转 run”，以及上面说的片段重新猜。
  它没有 UBA（Unicode 双向算法），不处理 RLM/RLE/RLO/PDF。

---

## 1. 生成文字图像的代码路径

所有判断都发生在排版阶段，绘制阶段只是按数组顺序、按 `pos->x` 落笔：

```
TTF_UpdateText / TTF_GetTextSize
  └─ LayoutText                        src/SDL_ttf.c:4494
       └─ TTF_Size_Internal            src/SDL_ttf.c:3676
            └─ GetCachedGlyphPositions src/SDL_ttf.c:3627   (按 text+direction+script 缓存)
                 └─ CollectGlyphs      src/SDL_ttf.c:3579
                      └─ CollectGlyphsWithFallbacks  src/SDL_ttf.c:3534
                           ├─ CollectGlyphsFromFont  src/SDL_ttf.c:3315
                           │    └─ hb_shape(整段 text, direction, script)   :3327/:3340
                           └─ FillFallbackSpan       src/SDL_ttf.c:3498
                                └─ CollectGlyphsWithFallbacks(片段的 6 个字节)
                                     └─ ReplaceGlyphPositions  src/SDL_ttf.c:3465
```

绘制：

```
Render_Line_TextEngine   src/SDL_ttf.c:1432   (生成 TTF_DrawOperation，i 从 0..len 顺序)
   x = xstart + FT_FLOOR(pos->x) + glyph->sz_left      :1462
Render_Line (surface)    1185-1205            同上，直接 pos->x
```

关键点：

1. **`pos->x` 的累加方向是固定的“从左到右”**：`CollectGlyphs` 里
   `pos->x = x; x += pos->x_advance;`（3604-3608）。打印顺序 = 数组下标
   顺序 = 从左到右。RTL 不是绘制时翻转，而是 shaping 阶段 HarfBuzz 就把字形
   数组按视觉顺序返回了（`hb_buffer_reverse`，`hb-ot-shape.cc:1134`，条件
   是 `HB_DIRECTION_IS_BACKWARD`）。所以**任何“左右侧”的差异都能在
   `pos->x` / cluster rect 上看出来**，屏幕像素只是它的忠实投影。

   唯一的例外是 `TTF_Size_Internal` 的 RTL 分支（3767-3809）：它先令
   `x = positions->width26dot6`，再**逆序**走数组、`x -= pos->x_advance`，
   用来求包围盒。这段只算宽高，不改 `pos->x`，也不参与绘制。

2. **方向只在一处进入 shaping**：`hb_buffer_set_direction(hb_buffer,
   (hb_direction_t)direction)`（3327）。整个 `TTF_Size_Internal` 调用只传
   一个 `direction` 值。

3. 换行时 `GetWrappedLines` 会逐行调用 `TTF_Size_Internal(...)`，仍传同一个
   `direction`（候选切点测量在 `:4094`），所以同一行内不会出现“按 run 分段
   重新定向”。但要注意同一函数里为求行宽的回退分支用的是
   `font->direction` / `font->script`（`:4177`），不是传进来的 `direction`——
   当文本级方向与字体级方向不同时，换行宽度按字体方向算。不影响本文的单行例，
   但排版多行招牌时要留意。

---

## 2. 哪些字节归入被替换的簇

### 2.1 缺字是怎么被发现的

基线字体对**整段** 14 字节做一次 `hb_shape`，方向为 INVALID 时由
`hb_buffer_guess_segment_properties` 按首个强字符猜（ש → Hebrew → RTL）。
得到 6 个字形槽，其中两个汉字得到 `glyph index 0`（notdef）。插桩后
回退替换**之前**的实际数组（见 §6 复现方式）：

```
glyph 0: byte_offset=12  index=31  .SF Hebrew
glyph 1: byte_offset=10  index=14  .SF Hebrew
glyph 2: byte_offset= 8  index=29  .SF Hebrew
glyph 3: byte_offset= 5  index= 0  .SF Hebrew   ← 缺字（好）
glyph 4: byte_offset= 2  index= 0  .SF Hebrew   ← 缺字（你）
glyph 5: byte_offset= 0  index=52  .SF Hebrew
```

注意槽 3、4 的字节偏移是 **5、2**（不是 2、5）：整段已按猜出的 RTL 反转，
所以“好”排在“你”前面。这两槽是连续运行，跨度取到两者最小/最大值。替换
之后数组里两个字形的顺序会随片段的方向变（见 §2.3）。

`CollectGlyphsWithFallbacks` 扫描 `pos->index == 0` 的**连续槽位**
（3553-3572），这里得到槽区间 `[3,5)`，然后交给 `FillFallbackSpan`。

### 2.2 槽区间如何换算成字节区间

`FillFallbackSpan`（3498-3532）用槽的 `offset` 求字节范围的上下界：

- `min_offset = min(槽 3 的 offset 5, 槽 4 的 offset 2) = 2`
- `max_offset = max(...) = 5`；因为 `pos[5].offset = 0` 不大于 5，走 else
  分支：从 `text + 5` 步进一个 UTF-8 字符（好，3 字节）→ `max_offset = 8`
- 于是 `span_length = 8 - 2 = 6`，即字节 **`E4 BD A0 E5 A5 BD`**（你、好）

注意边界取的是**槽后一个字形**的字节偏移；若该偏移不更大（RTL 常见），
则退化为“从最大偏移再步进一个 UTF-8 字符”。所以替换区间与“簇”不是同一个
概念——它是字形槽的字节外包。

替换单位是**字形的连续槽运行**，不是字符，也不会把夹在中间的实字吞进来。
`你 ל 好`（缺、有、缺）会被切成两个片段分别处理（`probe19`）：

```
FillFallbackSpan ... glyphs[0..1] bytes[0..3)
FillFallbackSpan ... glyphs[2..3] bytes[5..8)
```

中间 `D7 9C`（ל）始终留在基线字体里，位置由基线 shaping 决定。RTL 下
数组是视觉顺序，但“连续”是按数组下标判断的；逻辑上相邻的缺字在数组里也
相邻（大小相同），所以这里碰巧没问题。真正会跨越实字的是组合符合并进同一
簇的情形（§2.4）。

### 2.3 替换回来的字形如何落到数组里

- 片段 `text+2`、长度 6，重新走一遍 `CollectGlyphsWithFallbacks`
  （`SDL_ttf.c:3526`），即**又开一个 hb_buffer 单独 shaping**。
- `ReplaceGlyphPositions`（3465-3494）：
  - `initial_offset = min(被替换首槽 offset, 被替换末槽 offset)`
    = `min(5,2) = 2`；
  - 用新字形数组覆盖 `[3,5)`；
  - 每个新字形的簇偏移**加上** `initial_offset`（3490-3492）。

结果（INVALID，片段只含“你好”6 字节，首个强字符是 Hani→LTR，片段偏移 0、3）：

```
glyph 3: byte_offset=2  index=2886  Hiragino Sans GB   （你）
glyph 4: byte_offset=5  index=1914  Hiragino Sans GB   （好）
```

换成显式 RTL 时，片段按 RTL shaping，片段内偏移变成 3、0，加 2 后为 5、2：

```
glyph 3: byte_offset=5  index=1914    （好）
glyph 4: byte_offset=2  index=2886    （你）
```

**字节归属不变（都是 2..8），变的只是两个字形在数组里的先后。**

### 2.4 一个会误导人的边界情况：缺字与实字共用簇

文本 `ש U+0301 ל`（`D7 A9 CC 81 D7 9C`）。U+0301 在 `.SF Hebrew` 里缺字，
但 HarfBuzz 把它和 ש 合进了一个簇；基线 shaping 出来是

```
glyph 0: offset=4 index=29  ל
glyph 1: offset=0 index=0   (缺字的组合符)
glyph 2: offset=0 index=52  ש
```

缺字槽 `[1,2)` 的 `min=max=0`，`pos[2].offset = 0` 不大于 0，于是走 else：
从 `text+0` 步进一个 UTF-8 字符 → 2。被替换的字节是 **0..2（只有 ש）**，
不含组合符的 `CC 81`。回退字体对这个只有 ש 的 2 字节片段单独 shaping，只
返回一个 ש 字形，替换掉槽 1；而槽 2 里基线字体自己的 ש 还在。**结果屏幕上
出现两个 ש，组合符消失**。

替换后（INVALID）的数组是：

```
glyph 0: offset=4  index=29    .SF Hebrew        ל
glyph 1: offset=0  index=1179  Arial Unicode MS  ש（回退替换进来的）
glyph 2: offset=0  index=52    .SF Hebrew        ש（基线原字形）
```

`zoom2_mark_fb_auto.png`（96pt）的像素按列看正好三团：左端 24..65 是 ל，
中间 78..134 是回退字体的 ש，右端 144..203 是基线字体的 ש——三团里没有
组合符的痕迹，但两团 ש 的来源不同。`zoom2_mark_fb_ltr.png` 是同一现象在
LTR 下的镜像（两团 ש 在左，ל 在右）。

同时，两个槽都挂着 `offset = 0`，`CalculateClusterLengths` 把它们并成一个
对外簇 `[0,4)`（0 到下一个簇 4 的差）。也就是说：

- 对外报告的簇字节 = 0..4（ש 与组合符）；
- 实际被回退替换的字节 = 0..2（只有 ש）。

二者不一致，正是“多出一个字形”的原因。读簇信息时不能把“簇长度”当成
“替换长度”。

---

## 3. 字形实际落在招牌的哪一侧

用 `TTF_GetTextSubString` 读簇矩形（x 相对文本左上角，向右增大）；
`TTF_GetTextSize` 得到整体 196×58（INVALID/RTL）与 199×58（LTR）。
下表是同一 14 字节词的实测 x 区间（px，48pt）：

| 字节 | 内容 | INVALID | RTL | LTR |
|---|---|---|---|---|
| 0..2  ש | 右端 166..196 | 右端 166..196 | 左端 3..33 |
| 2..5  你 | 67..113（好在右） | 115..161（好在左） | 36..82 |
| 5..8  好 | 117..162 | 69..114 | 86..131 |
| 8..10 ל | 44..65 | 44..65 | 134..155 |
| 10..12 ו | 34..39 | 34..39 | 160..165 |
| 12..14 ם | 左端 3..28 | 左端 3..28 | 右端 171..196 |

读法：

- **INVALID 与 RTL 下“首字节在右、末字节在左”**：RTL 段落方向把逻辑起点放
  在右边。两者差异只在汉字岛内部：INVALID 时 HarfBuzz 对“片段”再猜一次
  （Hani→LTR），汉字岛按 你(67..113) → 好(117..162) 从左到右排；显式 RTL 时
  片段随段落方向 RTL，岛内变成 你(115..161) 在右、好(69..114) 在左。
- **LTR 下整体镜像**：ש 到左端、ם 到右端，汉字岛也改成 你(36..82) →
  好(86..131)。

绘制侧没有第二次翻转：`Render_Line_TextEngine` 按 `i = 0..len` 顺序把
`pos->x` 变成 `draw_op->dst.x`（1446-1503），`Render_Line` 直接
`x = xstart + FT_FLOOR(pos->x) + image->left`（1203）。因此**看
`TTF_GetTextSubString` 的 `rect.x` 就等于看像素落点**；没有“右对齐”参与，
`xstart` 只在有负 x 边界时整体右移（3818-3823）。

一个容易误读的诊断细节：`TTF_SubString.flags` 里的方向不是 Unicode 双向
类别，而是**相邻两个渲染字形字节偏移的增减**推出来的
（`Render_Line_TextEngine` 1519-1537）。所以上面 INVALID 的词里，汉字岛的两个
簇分别报 `RTL`（你，0x005）和 `LTR`（好，0x004）——第一个岛字形因为“从上一
个 RTL 字形走到它”而继承 RTL。**判断岛的方向要用 x 位置，不要只看 flags。**

---

## 4. 库接收的段落方向 vs 库能自行完成的双向排版

### 4.1 库接收的：一个整段的方向

- `TTF_SetFontDirection(font, dir)`（`SDL_ttf.c:5944`）把方向存在 `font->direction`；
  `TTF_SetTextDirection(text, dir)`（4732）存在 `text->internal->layout->direction`，
  优先于字体。
- 每次 shaping 只把它当成一个 `hb_direction_t` 传给**整段**缓冲区
  （`hb_buffer_set_direction`，3327）。没有任何按段落/按 run 的划分。
- `TTF_GetTextDirection`（4751）返回的是**你设置的值**；未设置时返回
  `TTF_DIRECTION_INVALID`，哪怕 HarfBuzz 已经猜出了实际方向。
- 方向还是位置缓存的键之一（3634），并且直接写进每个簇的 flags
  （`cluster->flags = direction;`，1539）。

### 4.2 库能自行完成的：只有三种局部行为

1. **猜基准方向**（仅当 `direction == INVALID`）：
   `hb_buffer_guess_segment_properties` 取第一个强字符的 script 决定
   `props.direction`（`external/harfbuzz/src/hb-buffer.cc:664-687`）。这就是
   “段落方向由内容决定”的全部。

   代码上 `script` 优先：`CollectGlyphsFromFont` 在 `hb_buffer_set_script`
   之后才调用 `hb_buffer_guess_segment_properties`（3332-3333），只要
   script 非 0，`guess_segment_properties` 就不再覆盖它，只剩方向还需要推。
   实测同一个词：`script=0`（未设）与 `script='Hebr'` 都排成 RTL；
   `script='Hani'` 排成 LTR（`probe18`）。所以在 INVALID 下想稳定控制方向，
   设 script 比依赖首字符更可靠。
2. **按脚本原生方向做 shaping，再把输出转回请求的视觉方向**：
   `hb_ensure_native_direction`（`external/harfbuzz/src/hb-ot-shape.cc:580-637`）
   在请求方向与 script 原生的水平方向不一致时，先反转字素、把 buffer 的内部
   方向翻成原生方向去套用 GSUB/GPOS，最后（`:1134`，`HB_DIRECTION_IS_BACKWARD`
   时）再整体反转输出。净效果是“字形形状正确、视觉顺序服从请求方向”——
   所以显式 LTR 下希伯来字母仍是正确的希伯来字形，但整词按逻辑顺序从左往右
   摆放（视觉上读起来是反的）。对“纯数字 run”还有例外（`:598-625`），使其
   按 LTR 成形。
3. **回退片段重新猜一次**：`FillFallbackSpan` 对片段另开 hb_buffer
   （3526），片段只包含缺字字节。若段落方向是 INVALID，`guess_segment_properties`
   会按**片段自己的**首个强字符猜：汉字片段→Hani→LTR；希伯来片段→Hebr→RTL；
   纯数字片段→Common→默认 LTR。若段落方向已显式给出，片段就用同一个方向，
   再由第 2 条“原生方向 shaping + 输出反转”处理。

   这就是 `INVALID` 与显式方向唯一能造成视觉差异的环节。实测
   `A שלום B`（基线 Hiragino，回退 Arial Unicode）：

   ```
   INVALID : A 在最左，希伯来片段自身猜成 RTL，占 39..136，B 在 140..169
   LTR     : 希伯来片段随请求方向 LTR 摆放（ש 在 39..69），字形仍是希伯来
   RTL     : 整段反转，A 到 135..171，B 到 3..32
   ```

   所以“片段会不会被重新定向”取决于段落方向是否 INVALID，而不取决于片段
   内容——内容只决定 INVALID 时猜成什么。

**没有做的**：UBA 的逐字符双向类别、LRE/RLE/PDF/LRI/RLI/PDI、RLM/LRM、按
run 的基方向解析，都没有。实测 `abc‮def`（U+202E RLO）在 INVALID 下按
`abcdef` 绘制；`abc‏ שלום`（RLM）和 `‪שלום‬`（LRE…PDF）里的控制符只是变成
零宽簇，不改变任何位置（§6 的 `probe16`/`probe21`）。双向控制符不被解析，
意味着“一段里混排两种强方向文本”只能靠把文本拆成不同的 `TTF_Text`/调用
分别设置方向，或者依赖回退片段恰好被重新猜对。

**一个容易误判的副作用**：`TTF_SubString.flags` 的方向位是
`Render_Line_TextEngine` 用“相邻两个渲染字形的字节偏移谁大谁小”推出来的
（1519-1537），不是 Unicode 双向类别。所以一个字形的 flags 描述的是“从上一个
字形走到它的方向”，而不是它所在 run 的方向。主例 INVALID 下，你(2..5) 报
RTL、好(5..8) 报 LTR，但两者实际是从左到右排的 LTR 岛。诊断时以 `rect.x`
为准，不要用 flags 推断段落方向。

### 4.3 用绘制位置区分两者的三个例子

**例 A：`abc שלום def`，单字体 Arial Unicode，看拉丁字母的方向**

- `INVALID`：首强字符 `a` → 整段 LTR。x 递增：
  `a@1 b@30 c@55 ש@94 ל@126 ו@148 ם@166 d@206 e@233 f@259`。
  拉丁词正常，**希伯来词被“按逻辑顺序从左往右”画出来（镜子字）**。
  这说明库只猜了整段方向，没有逐 run 处理。
- `RTL`：整段反转：`f@0 e@14 d@41 ם@83 ו@109 ל@125 ש@150 c@195 b@221 a@246`。
  **拉丁词也反了**（左边 `fed`、右边 `cba`），说明你设置的方向被无条件套在
  整段上，而不是 UBA 的“拉丁保持 LTR、只说希伯来 RTL”。
- 判据：拉丁字母反向 ⇒ 你设置的方向在整段生效；只有希伯来词镜像而拉丁正常
  ⇒ 你看到的是 HarfBuzz 的基准方向猜测。

**例 B：`שלום 2024`，同样的字节，看数字落在哪一侧、按什么顺序**

- 基线 `.SF Hebrew` + 回退 `Hiragino`，`INVALID`：数字从**回退片段**来，
  片段按 Common→LTR 成形，位置为 `2@2 0@34 2@66 4@97`（从左到右，位于
  招牌左半），希伯来在右半。画面读作 `2024 שלום`。
- 同样的文本，**单个** Arial Unicode 字体，`INVALID`：整段按首强字符猜成
  RTL，数字被整体反转，x 为 `4@0 2@28 0@56 2@82`。画面读作 `4202 שלום`。
- 同样的文本、回退场景，显式 `RTL`：片段也按 RTL 成形，同样得到 `4202`
  （`4@1 2@34 0@66 2@98`）。
- 判据：最左的数字是字节 9（`2`）还是字节 12（`4`）。数字是否来自回退片段，
  会改变它是否被“重新猜方向”，这是“库自行双向”与“接收方向”最直接的
  分界线。

**例 C：汉字岛（本文的主例）**

同一 14 字节、同一组字体，只改 `TTF_Direction`：

| 设置 | 你(2..5) 的 x | 好(5..8) 的 x | 岛内阅读方向 |
|---|---|---|---|
| INVALID | 67..113 | 117..162 | 你左好右（LTR） |
| RTL | 115..161 | 69..114 | 你右好左（RTL，字序被反转） |
| LTR | 36..82 | 86..131 | 你左好右（整段都 LTR） |

`INVALID` 与 `RTL` 的希伯来字位置逐像素相同，唯一的不同就是岛上这两个
字的落点（整体宽度几乎一样，67..162 vs 69..161；宽度差来自两个字体在 48pt
下的亚像素舍入）。这正好把“你给的段落方向会被套到回退片段上”与“库会按片段
内容自己猜”分开。

同一个岛的另一种组合——让基线字体没有的是一整段连续的 CJK、两侧是希伯来
——如果只用一个字体（Arial Unicode，汉字/希伯来都齐），就没有回退片段，
整段都随段落方向走：INVALID 与 RTL 的结果逐像素相同（`probe21`）。这也从
反面说明上面的差异确实来自“片段重新猜方向”这一步，而不是绘制阶段。

---

## 5. 一个与落位有关的缓存陷阱

`TTF_AddFallbackFont`（2294-2331）在末尾只调用 `UpdateFontText(font, NULL)`
（把已有 `TTF_Text` 标记为需要重排），**没有**调用 `Flush_Cache`；对比
`TTF_RemoveFallbackFont`（2335-2369）在 2367 行调用了 `Flush_Cache`。

后果是：先排版、后加回退字体时，文本会重排，但 `GetCachedGlyphPositions`
（3627）仍按 `(direction, script, length, bytes)` 命中旧的位置缓存，于是继续
用“基线字体的 notdef 字形”落位。实测（`probe28` 与 `probe15`，48pt，词
`ש 你 好 ל ו ם`）：

```
排版（无回退）              ：你=44px, 好=44px（notdef 宽度）
AddFallbackFont + UpdateText：你=44px, 好=44px（缓存命中，没变）
SetFontSize 48→49→48 之后    ：你=46px, 好=45px（回退字体的实测宽度）
新建 TTF_Text（回退已注册）  ：你=46px, 好=45px
```

`TTF_AddFallbackFont` 之后 `TTF_UpdateText` 只重跑了 `LayoutText`，而
`TTF_Size_Internal` 拿到的仍是旧缓存里的 `GlyphPositions`——连 `pos->font`
都还是基线字体，所以回退字形根本没被用上。`TTF_RemoveFallbackFont` 反而
在 2367 行调用了 `Flush_Cache`，一加一减不对称。

因此“招牌上实际画的是不是回退字形”还取决于回退字体是否在**第一次排版前**
注册。稳妥做法：`TTF_AddFallbackFont` 之后强制一次会调用
`Flush_Cache` 的操作（例如 `TTF_SetFontSize` 往返），或始终先注册再创建文本。

---

## 6. 复现方式

所有探针和产物都在 `build/rtl-probe/`（`build/` 已被 `.gitignore` 忽略），
未修改仓库源码。为了观察字形槽与片段替换，另拷贝了一份 `src/SDL_ttf.c`
到 `build/rtl-probe/instr/SDL_ttf_instr.c`，只在
`FillFallbackSpan`（片段字节范围与替换字形）和 `CollectGlyphs`（原始 reorder
后的槽位数组、每个槽的字节偏移与 x）里加 `TTF_PROBE_LOG` 环境变量控制的
`SDL_Log`，并单独链接成 `libSDL3_ttf_probe.0.dylib`；原始
`build/libSDL3_ttf` 未受影响。所有“原始槽位”与“片段字节范围”数据都来自这份
插桩库，位置/x 数据在 stock 库上复现一致。

```sh
# 编译探针（示例）
clang -std=c99 -Iinclude -I<SDL3 prefix>/include probe18.c \
  -Lbuild -lSDL3_ttf -L<SDL3 prefix>/lib -lSDL3 \
  -Wl,-rpath,$PWD/build -Wl,-rpath,<SDL3 prefix>/lib -o probe18
./probe18        # 三种方向 + 单字体对照的位置表
TTF_PROBE_LOG=1 ./probe7   # 打印字形槽、片段字节范围与替换字形
```

主要探针：

| 文件 | 用途 |
|---|---|
| `probe7.c` / `probe12.c` | 主例：汉字岛在 INVALID/RTL/LTR 下的落位 |
| `probe13.c` / `probe23.c` / `probe24.c` | 缺字组合符与基字共用簇的双字形现象 |
| `probe14.c` / `probe18.c` | 数字 2024/4202、abc–希伯来–def 的方向对照 |
| `probe15.c` | 添加回退字体后的位置缓存失效（须对 stock 库链接才能看到旧宽度） |
| `probe16.c` / `probe21.c` | RLM/RLE/RLO/PDF 不被处理 |
| `probe19.c` | 缺、有、缺三段各自的片段字节范围 |
| `probe22.c` | 文本级方向与字体级方向不同时，换行宽度按哪个算 |

渲染对照图：`big_word_auto.png`、`big_word_rtl.png`、
`big_latin_auto.png`、`big_latin_rtl.png`、`big_parens_rtl.png`、
`zoom2_mark_fb_auto.png`、`zoom2_mark_fb_ltr.png`。
