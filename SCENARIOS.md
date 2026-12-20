# 场景覆盖矩阵（通用性打磨第 1 轮，2026-12-20）

目的：把 agent 日常胶水场景逐个用 Moulang 真写一遍，量出「能写 /
写得别扭 / 写不出」的边界。本轮只记录缺口，不补语言能力。

方法：8 个场景，合成 fixture，离线可跑，通解命名（不绑具体
网站/商品/个人任务）。每个场景一份 `scenarios/<name>.mou` 和
一份同输入同输出的 `scenarios/<name>.py`（惯用 Python，用其
标准库——标准库差距正是要量的东西）。`sh scenarios/run_scenarios.sh`
逐个构建运行，要求 stdout 逐字一致、退出码一致；stdout 看不见
的副作用差距（复制 vs 移动、截断 vs 追加）单独断言并打印 GAP
行。该脚本已接入 `make test`。行数是 `wc -l` 总行数（含注释，
两边都含）。

## 矩阵结果

| 场景 | 状态 | Moulang 行 | Python 行 | 比 | 主要缺口 |
|---|---|---|---|---|---|
| fetch_report 抓取+报告 | 通（离线快照） | 140 | 26 | 5.38× | 无正则/HTML 实体/replace；真实抓取另有 net 限制（下） |
| log_batch 日志批处理 | 通 | 146 | 43 | 3.40× | 无正则、日期校验手写、split 空白语义 |
| api_merge API 数据拼装 | 通 | 174 | 39 | 4.46× | 无 json 序列化/类型查询，可选字段双探针 |
| file_organize 文件整理/批量改名 | **部分** | 103 | 36 | 2.86× | **无 rename/delete：只能复制，原件全留**；无 size/mtime |
| csv_json_convert JSON/CSV 转换 | 通 | 144 | 26 | 5.54× | 无 csv 模块（手写状态机）、无 json 转义、Float `%g` |
| watch_diff 定时检查+diff 告警 | **部分** | 112 | 37 | 3.03× | **无跨运行 append：历史日志每跑一次被截断**；时钟无日期格式 |
| text_extract 文本抽取汇总 | 通（很别扭） | 172 | 20 | 8.60× | 无正则：邮箱/URL/日期全手写扫描器 |
| proc_orchestrate 子进程编排 | 通（受限） | 61 | 23 | 2.65× | 无 stdin 管道/env/cwd/并行，命令逐个声明 cap |

合计 1052 vs 250 行，4.21×。对照：bench 三任务（窄口径、
避开正则类需求）行数比 1.60–1.78×（BENCH.md M8 节）。本轮
场景故意覆盖胶水全表面，差距主要来自 Python 标准库模块
（re/csv/json/html/collections），不是语法本身。8 个场景核心
逻辑全部跑通、stdout 与 Python 逐字一致、退出码一致
（watch_diff 告警退 2，两边同）；2 个场景终态不对（上表粗体）。

运行证据（2026-12-20 本机）：

```
PASS scenario fetch_report (exit 0, mou 140 lines, py 26 lines, stdout identical)
PASS scenario log_batch (exit 0, mou 146 lines, py 43 lines, stdout identical)
PASS scenario api_merge (exit 0, mou 174 lines, py 39 lines, stdout identical)
PASS scenario file_organize (exit 0, mou 103 lines, py 36 lines, stdout identical)
GAP  file_organize: no rename/delete, mou inbox still holds 8 originals, py holds 0
PASS scenario csv_json_convert (exit 0, mou 144 lines, py 26 lines, stdout identical)
PASS scenario watch_diff (exit 2, mou 112 lines, py 37 lines, stdout identical)
GAP  watch_diff: no append across runs, mou history 1 line after 2 runs, py 2 lines
PASS scenario text_extract (exit 0, mou 172 lines, py 20 lines, stdout identical)
PASS scenario proc_orchestrate (exit 0, mou 61 lines, py 23 lines, stdout identical)
```

## 缺口清单（按严重度）

### S1 写不出 / 终态错误

1. **无 rename/delete**（file_organize）。`IoWriteDir` 只有
   write/mkdir；探针 `caps.d.rename(...)`、`caps.d.remove(...)`
   均 E_SEMA_006。整理只能复制、原件 8/8 留下；清理旧文件、
   原子替换（写临时文件再 rename）同样做不到。绕法：proc 调
   `mv`/`rm`——但命令要逐个声明 cap，且绕开 io 作用域复查，
   与能力模型相悖。
2. **无跨运行 append**（watch_diff）。io.write 语义是进程内
   首次截断、后续追加；新进程第一写又截断。历史/审计日志、
   增量报告、状态追加全部做不到，实测跑两次历史只剩 1 行
   （Python append 2 行）。绕法：先读回旧内容再整体重写
   （文件越大越贵，且读 cap 要另声明）。
3. **net 只有 GET**：无 POST/body、无请求头（鉴权
   `Authorization` 发不了）、不跟随重定向（本地探针：302
   原样返回 status=302、空 body）、响应头不可见（Response
   只有 body/status）。探针 `caps.net.post(...)` E_SEMA_006。
   多数真实 API（带 token、POST 查询、分页 Link 头）走不通；
   本轮 fetch_report 因此只用离线快照验证解析+报告段。
4. **caps 作用域是编译期字面量**：路径/host/命令写死在
   program 块，args/env 改不了。通用工具（「整理任意目录」
   「查任意 host」）只能把作用域声明得宽（如 io.read_dir(".")）
   再靠参数选子路径，host 则无通配。审计面与通用性直接冲突，
   是设计取舍，但对「通用胶水」是第一约束，记录在案。
5. **Err 不可达，无法 log-and-continue**：Result 只有
   `result.is_ok` + `?`；探针 `r.code` E_SEMA_006。批处理里
   单个文件/单行失败时拿不到 code/message，要么整批中止
   （`?`），要么静默跳过（is_ok 分支）且说不出原因。
   Option 同理：存在性靠 `m.get(k) != none()`（实测可用，
   但 SPEC 只写了 option.or，未文档化）。

### S2 每写一次手滚一次

6. **无正则**：text_extract 8.60× 是全场最痛；fetch/log 的
   解析也各手写扫描。Python 三行 `re.findall` 对 Moulang
   约 90 行扫描器（邮箱/URL/日期/TODO）。
7. **JSON 只进不出**：无 `json.stringify`/转义（探针
   E_SEMA_006），api_merge 与 csv_json 各手写一份
   `json_escape`（约 17 行/份）；无类型查询/is_null，可选
   字段（缺失 vs null）要 is_ok 探针 + 重取 + as_str 再探针
   + 重提取（api_merge `opt_str`）；Float `.str` 是 `%g`
   （80 → `"80"`），JSON 输出要手动补 `.0`。
8. **字符串标准库薄**：无 replace/lower/upper/starts_with/
   ends_with/pad/repeat/split_whitespace（探针均 E_SEMA_006）。
   本轮重复手写的 helper：`lower`×2（字母表查表法，无
   char-from-code）、`json_escape`×2、`pct_text`×2、
   `bump`（Map 计数）×3、`replace_all`（split+join 拼）。
   starts_with 缺位使 URL/前缀判断用 slice 比对（越界靠
   slice clamp 兜底，能跑但读着心虚）。
9. **无 CSV/HTML 模块**：csv 状态机手写约 40 行（引号/
   双写引号/内嵌换行/CRLF）；HTML 实体解码手写 5 个
   replace、去标签手写扫描。TOML/YAML/INI 配置格式同样
   没有（env 能读，但改不了 caps，见 S1-4）。
10. **日期时间几乎空白**：`clock.now()` 只有 epoch 秒；
    无格式化/解析、无单调毫秒、无 sleep（探针
    `caps.c.sleep` E_SEMA_006）。定时检查靠外部 cron，
    报告打不出可读时间戳，「3 天前」要手算历法；日志时间
    校验只能 slice 比对位置。
11. **proc 编排受限**：无 stdin 管道（`sort | uniq -c` 要
    落临时文件再喂）、无 env/cwd、无并行、超时写死 120 秒
    不可调、每个命令一个 cap 声明（命令集编译期固定）。
    非零退出码处理本身顺畅（grep 无匹配 exit 1 正常聚合）。
12. **文件元数据只有 kind**：stat 只回 1/2/3，无 size/mtime。
    按大小/日期整理、清理过期文件、mtime 判变更都做不到；
    无 glob、无递归遍历 helper（list_dir+stat 递归可手写）。

### S3 语言人体工学

13. **无 for/break/continue**（探针：break 是未定义名
    E_SEMA_001，for 语法 E_PARSE_005）：全场 index-while；
    fetch_report 的嵌套扫描被迫用 done 标志 + 三层嵌套 if
    金字塔。无闭包/map/filter/fold。
14. **List/Map 操作薄**：无 slice/reverse/contains/index_of/
    pop/remove（探针 E_SEMA_006）；sort 键只许 Int/Str，
    Float 排序靠放大成 Int 键；多字段排序靠平行表同序
    sort_by 线程化（api_merge 三表两轮）。Map 键只许 Str
    （id 要 `.str` 来回转）、无 remove/values；集合用
    `Map<Str, Int>` 冒充（watch_diff/text_extract）。
15. **无字符串插值/格式化**：报告拼装全是 `+` 链 +
    `.str`；只有 float.format_fixed，无 pad/对齐/千分位。
16. **数学函数薄**：无 abs/min/max/sqrt/pow/round/floor
    （探针 float.sqrt E_SEMA_006）；watch_diff 手写 abs。
17. **结构体无 record update/默认值**（M9 已记录）：累加器
    结构体每轮整表重建（log_batch Acc 六字段线程化）。
    多返回值靠结构体，无元组。
18. **Unicode 按字节**：`"价格表".len` = 9，slice(0,1) 切出
    非法 UTF-8 单字节（探针实测）；无码点迭代，lower 只能
    ASCII。中文文本抽取/截断要自己守边界。
19. **Bytes 类型是死的**：类型表里有，无构造/操作入口；
    二进制实际靠 Str 字节透明进出 io（256 字节全值复制
    sha256 一致，探针实测）——能跑但未文档化，SPEC 甚至
    说 Str 不能含 NUL（指字面量）。stdin 同理：
    `io.read("/dev/stdin")` 实测可用，未文档化。
20. **编码/哈希无内置**：sha256/base64/urlencode 都没有，
    proc_orchestrate 靠外部 sha256sum；URL query 拼装要
    手写百分号转义。压缩/zip、SQLite 同样没有（proc 绕）。
21. **mem 预算按累计分配**（v1.0 已定版语义）：长批处理
    预算要按总分配估，log_batch 这类逐行 split 的 RSS
    高于 Python（BENCH.md M9 已记录），场景程序 budget
    都给了 64MB 余量。

## 做得顺的地方（对照记录）

- 8/8 核心逻辑跑通且与 Python 输出逐字一致；确定性排序
  （map.keys 升序 + sort_by 稳定）使报告可 diff。
- json.parse 树 API 吃嵌套载荷顺畅；list_dir + 目录作用域
  使日志/整理类程序权限面一处可审计。
- proc 非零退出、sys.exit(2) 告警码、@limit/预算语义在
  场景里都无摩擦。
- 诊断质量：所有「写不出」探针都回单行 JSON +
  E_SEMA_006 + fix_hint，agent 能据此改道，不会瞎猜。

## 下一轮候选（按收益/成本粗排，未排期）

与 DESIGN.md 1.1+ 队列（内存回收、record update）并行评估：
io 目录作用域补 rename/remove/append（能力形状不变，治
S1-1/2）；`result.err` 或等价入口 + Option 存在性文档化
（S1-5）；str.replace/lower/starts_with/ends_with（S2-8，
一行一个入口）；json.stringify + json 类型查询（S2-7）；
net 请求头/POST/重定向选项（S1-3，安全面要重新审计）；
日期格式化（S2-10）；正则（S2-6，体积最大，单独评估
是做子集还是继续不做）；csv 模块（S2-9）；for/break
（S3-13，语法加法）。

---

# 第 2 轮（2026-12-20）：按缺口补通用能力后复测

补齐 S1 全部与高频 S2（细节见 SPEC_FOR_AI.md 标「第 2 轮」处）：
io rename/remove/append + stat_size/stat_mtime、net.request
（POST/body/请求头/重定向逐跳复查/Response.headers）、通配
net 作用域、cap.narrow（args/env 只能收窄声明作用域）、
result.error + option.is_some/is_none、str.replace/lower/upper/
starts_with/ends_with/split_whitespace、list.slice/reverse/
remove/contains/index_of、json.stringify/type_of/is_null +
构造器、time.format/parse（UTC 基本件）、re.find_all/is_match/
replace（Thompson NFA、无回溯、左most-最长，无捕获提取）、
for-in + break/continue。8 个场景 .mou 全部改用新能力，
.py 一字未动，stdout 逐字一致、退出码一致不变；副作用断言
由 GAP 反转为终态正确（inbox 两边皆空、history 两边皆 2 行）。

## 矩阵结果（第 2 轮）

| 场景 | 状态 | Moulang 行 | Python 行 | 比 | 第 1 轮比 | 剩余主要差距 |
|---|---|---|---|---|---|---|
| fetch_report | 通（离线快照） | 79 | 26 | 3.04× | 5.38× | 无 HTML 模块（实体/去标签手写）、平行表排序 |
| log_batch | 通 | 85 | 43 | 1.98× | 3.40× | 无 Counter（bump/counter_section 手写） |
| api_merge | 通 | 108 | 39 | 2.77× | 4.46× | Json 树访问啰嗦、无 indent 序列化（手拼缩进） |
| file_organize | 通（真移动） | 58 | 36 | 1.61× | 2.86× 部分 | 分类 if 链 vs dict 字面量 |
| csv_json_convert | 通 | 113 | 26 | 4.35× | 5.54× | 无 csv 模块，状态机约 45 行占大头 |
| watch_diff | 通（append 历史） | 80 | 37 | 2.16× | 3.03× 部分 | Json 树访问、pct 手写 |
| text_extract | 通 | 65 | 20 | 3.25× | 8.60× | 无捕获组（TODO 前缀手剥）、program/caps 样板 |
| proc_orchestrate | 通（受限） | 57 | 23 | 2.48× | 2.65× | proc 限制不变（下） |

合计 645 vs 250 行，**2.58×**（第 1 轮 1052 vs 250，4.21×）。
无「写不出/终态错」：2 个部分场景终态已与 Python 一致。
行数差的构成也变了：剩下的主要是 program/caps/budget 样板
（每场景 8–14 行，Python import 3–5 行）、Json 树逐字段访问、
无 csv/html/Counter 等模块、报告字符串拼接（无插值/格式化）。

## 还剩的缺口（本轮未做及理由）

- **csv/html 模块**（csv_json 4.35×、fetch 3.04× 的主因）：
  本轮 S2 清单未列，体积与语义面（方言、实体表）需单独评估。
- **proc stdin/env/cwd/并行/超时可调**：能力形状变更，
  安全面要重新审计，本轮未动。
- **json.stringify 无 indent/键序选项**：object 键升序是
  确定性设计；indent 版（stringify_pretty）是明确的下一步
  小件，api_merge 手拼缩进约 12 行可省。
- **正则无捕获提取/反向引用/环视**：NFA 保证无 ReDoS 的
  代价；捕获组提取可在 NFA 上加标签实现，留待需求证明。
- **Map remove/values、集合类型、Counter**；**字符串插值/
  pad/对齐**；**数学函数 abs/min/max/sqrt/round**（pct/abs
  仍手写）；**record update**；**Unicode 码点**（lower 仍
  ASCII、len 按字节）；**Bytes/stdin 文档化**；**哈希/编码
  （sha256/base64/urlencode）**；**mem 累计计量**；**sleep/
  单调时钟**；**glob/递归遍历 helper**。均为 S2/S3 尾巴，
  本轮按「只补场景证明需要的高频项」未扩面。
- **caps 作用域仍声明为上限**：narrow 解决「通用工具锁到
  本次目标」，但声明本身仍须覆盖全部可能目标（如
  `io.read_dir(".")`），审计面与通用性的取舍不变，只是
  运行时可收窄、越界即拒。

验证（2026-12-20 本机）：`make test` 303 PASS 无 FAIL
（含 scenarios 与 m11 stdlib/io/net/for 双后端）；
`make selfhost` full A/B 437 PASS（self-gen-c/asm
boot/A/B 逐字节一致）；m11 程序 ASan/UBSan 运行时抽查
无报告。
