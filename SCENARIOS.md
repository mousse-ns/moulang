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

# 第 3 轮（2026-12-20）：多种测试 + 按结果修复

本轮先测后修：正确性边界、权限面、诊断质量、性能/内存、长批
处理、错误恢复六个面逐项探针（证据数字均 2026-12-20 本机实测，
探针程序未入库，关键用例已沉淀为 tests/m12_* 与 err_* 回归），
再按测试结果与第 2 轮剩余缺口补高频项，场景 .mou 改用新能力
复测（.py 一字未动）。

## 测试矩阵与结果

### 权限面（越界必拒）

- io：`../`、绝对路径、`sub/../../`、符号链接文件/目录指向
  作用域外、经 symlink 父目录写、write/append/rename 双向/
  remove/mkdir 逃逸、空路径——全部 `E_CAP_001`；树内 symlink
  与 `sub/../ok.txt` 合法；作用域外 secret 完好、无逃逸文件
  产生。
- cap.narrow：收窄到子目录可读、收窄后逃逸拒；放宽尝试
  （`..`、绝对路径、symlink 子目录）拒；net 收窄同 host 可、
  放宽拒、通配收窄裸后缀拒/子域可/`api.example.com.evil.com`
  拒；proc 收窄异命令拒/同命令可。全部 `E_CAP_001`。
- net（本地 server）：userinfo、file/ftp scheme、异 host、
  坏端口、localhost 作用域 DNS 私网、重定向到 127.0.0.2/
  localhost/userinfo——全部 `E_CAP_001`；空格 URL 与坏 method
  为 `E_NET_001`。
- proc：作用域 `./echo`、`echo;rm`、`echo hi`、`../bin/echo`、
  `/bin/../bin/echo`、`echo|cat`、`$(echo)`、空——运行时
  `E_CAP_001`；未声明命令编译期 `E_SEMA_006`。

探针发现并已修的真 bug（提交 2092f1c）：

1. **proc.run 每调用约 102 ms**：poll 循环在管道 EOF 后、reap
   后各空等一个 50 ms 切片（strace 确认 reap 后仍 poll 全 -1
   fd）。echo×10 进程内 1022 ms（Python subprocess 11.1 ms），
   proc_orchestrate 场景 616 ms vs py 57 ms。修：SIGCHLD
   self-pipe 唤醒 + reap 且全管道 EOF 立即退出。修后 echo×10
   13.3 ms、单次整程序 2.4 ms、mouc build hello 136→30 ms。
2. **proc 子进程 stdin 继承父进程**（cat 读到父 stdin）：环境
   权威泄漏 + 批处理挂起风险。修：plain run 的 stdin 改
   /dev/null；喂数据走 run_with 显式参数（下）。
3. **net 重定向到 `file:///etc/passwd` 返回 Ok**（非 http
   scheme 被当相对路径拼到当前 host，未真读文件但语义错误）；
   重定向循环返回第 6 个 302 为 Ok。修：非 http(s) scheme
   Location → `E_CAP_001`；超过 5 跳 → `E_NET_001`。
4. **json.parse 语法错误报 `E_JSON_002`**，与 SPEC 错误表
   不一致。修：对齐为 `E_JSON_001`（嵌套 >512 保持 002）。
5. **re.* 每调用重编译 pattern**：per-line re.replace 是长批
   处理陷阱。修：16 项 pattern 编译缓存，re_only_100k
   394→166 ms。
6. Float NaN 格式化为 `-nan`。修：规范为 `nan`/`inf`/`-inf`。

### 正确性边界（全部结构化错误、无信号崩溃）

json 空串/重复键 last wins/`1e20`→`1e+20`/尾随字符报错/
600 层嵌套 `E_JSON_002` 不爆栈；re 空 pattern、空文本、坏
pattern `E_RE_001`、`(a+)+$` 对 29 个 a+b 快速 false（无
ReDoS）；str/list/map 空集合语义（split 空串得 `[""]`、join
[] 为 ""、slice 越界 clamp、get 越界 none）；time 2023-02-29
拒、2024-02-29 往返 ok、24:00 拒；数值 to_int 溢出拒、除零/
模零 `E_ARITH_001` exit 3 带 file/line/col、INT64_MIN/-1
回绕、索引越界/Map 缺键 `E_INDEX_001`、float inf 进 json 为
null；256 字节全值经 io 读→写逐字节一致（含 NUL）。Unicode
按字节：`"价格表".len` = 9，lower 只折 ASCII（输项，见下）。

### 诊断质量（注入 15 类典型错误）

全部单行 JSON + code + file/line/col + expected + fix_hint；
typo 模块函数与未知字段带 candidates。零上下文一轮可修：
类型不匹配、arity、缺 effect（带 chain）、不可变赋值、未
定义名、缺 return、契约非 Bool、break 在循环外、Str+Int
拼接、? 非 Result、parse 错误。两个弱点已修（提交 d2caf37）：
未知模块 `yaml.parse(...)` 原报裸 undefined name 且
candidates 误导，现列出全部模块名；`for x in 5` 原报 desugar
临时量的 "type Int has no member 'len'" 且不提 for，现报
"for loop cannot iterate Int; expected a List" 单条诊断。

### 性能/内存/长批处理/错误恢复

- 场景计时（11 轮中位）：mou 约 1.1–1.6 ms vs py 约
  41–43 ms（启动主导）；proc_orchestrate 修前 616 ms（上）。
- bench --quick 复测（3 轮中位）：fetch mou 1.5 ms vs py
  80.3；logstats mou(asm) 43.9 vs py 61.6（RSS 34.1 vs
  12.0 MiB，内存不回收仍输）；api_merge 13.4 vs 52.9；
  kernel 31.5 vs py 427.4、C 16.2；startup 1.3 vs 25.3。
  与 BENCH.md M9 结论一致，无回退。
- 长批处理：200 文件×5000 行 = 1M 行、64.8 MB 日志，
  log_batch 形态程序 mou 2.1–2.5 s vs py 0.84 s；
  **mem_mb 需 1024–2048 之间**（≤1024 均 `E_BUDGET`）——
  累计分配约输入 20×、每行约 1.3 KB。归因：read_only
  107 ms、split_only 388 ms、no_re 1.62 s、full 2.5 s。
  根因：split 逐行逐字段拷贝 + arena 不回收（v1.0 定版
  语义）+ re 重编译（已缓存）。多文件：5000 小文件
  stat+read，mou 120 ms vs py 176 ms（mou 赢）。
- 错误恢复：10 个 JSON 项 5 坏，log-and-continue 全部跳过
  并报 code，ok=5 bad=5 exit 0；rename 批处理 1 个目标
  目录缺失 → moved=4 failed=1、失败文件留在 inbox、报
  `E_IO_002`，部分成功终态如实。
- 空输入边界：0/0 float mou 打印 `rate=nan` 继续运行，
  Python ZeroDivisionError 崩溃——行为差异记录在案。

## 按结果修复（提交 e58c7bd、e926217）

只做测试/场景证明值得的，每项双后端 parity + 自举一致，
tests/m12_stdlib.mou、tests/m12_proc.mou 自检含边界：

- **csv 模块**：`csv.parse`（RFC 4180/Python excel 语义；
  未闭合引号 `E_CSV_001`，Python strict=True 行为）、
  `csv.format_row`（最小引号、往返一致）。
- **html 小件**：`html.unescape`（HTML4 命名实体 + apos、
  数字引用、legacy 无分号集、C1 windows-1252 映射、无效
  码点 U+FFFD）、`html.strip_tags`（引号感知、注释去除、
  非标签 `<` 字面保留；非 HTML parser）。
- **Counter/集合 helper**：`map.bump/values/remove/
  keys_by_value`（值降序、平局键升序，即 Counter.most_common
  序）、`list.unique/sum/min/max`。
- **json**：`json.stringify_pretty`（插入序，同 Python
  dumps(indent=N)；stringify 保持键升序 canonical）、
  `json.items`、`json.get_int/get_str/get_float/get_bool`。
- **字符串**：`str.pad_left/pad_right/repeat/format`
  （`{}` 占位、`{{`/`}}` 字面花括号、不匹配 panic
  `E_STR_002`）。插值未做：语法改动成本高于 format 收益，
  且 format 已覆盖报告拼装与对齐表探针。
- **数学**：`int.abs/min/max`、`float.abs/min/max/floor/
  ceil/sqrt/round`（half away from zero，非 Python
  banker's）、`float.format_signed`（`+x.x` 报告形）。
- **正则捕获**：`re.captures/find_captures`。整匹配与
  find_all 的 leftmost-longest 完全一致，组跨度由锚定该
  跨度的优先级 Pike VM 提取（pattern 序、贪婪优先）；
  非 POSIX longest-submatch、非 Python leftmost-first；
  未参与组为 ""，重复组取最后一次；仍无回溯。
- **proc.run_with(argv, stdin, env, cwd)**（安全审计后）：
  stdin 经 pipe 喂入（与 stdout/stderr 交织防死锁、EPIPE
  安全）；env 为 KEY=VALUE 叠加继承环境，**拒绝 PATH 与
  LD_/DYLD_ 键**（`E_CAP_001`）——PATH 会重定向裸命令解析、
  loader 变量会向声明命令注入代码；cwd "" 继承、否则须
  为已存在目录。stdin/cwd 不扩大权威（argv 本可给任意
  路径、stdin 是程序自己的数据）。超时仍 120 s 不可调、
  无并行（5 参数超 asm helper 上限），记剩余缺口。

## 矩阵结果（第 3 轮）

| 场景 | Moulang 行 | Python 行 | 比 | 第 2 轮比 | 剩余主要差距 |
|---|---|---|---|---|---|
| fetch_report | 62 | 26 | 2.38× | 3.04× | 无 DOTALL 懒惰捕获（split 抽行）、样板 |
| log_batch | 76 | 43 | 1.77× | 1.98× | 样板、显式 Result ? |
| api_merge | 89 | 39 | 2.28× | 2.77× | put 链 vs dict 字面量、top 平局排序 |
| file_organize | 59 | 36 | 1.64× | 1.61× | 分类 if 链 vs dict 字面量 |
| csv_json_convert | 55 | 26 | 2.12× | 4.35× | 逐字段手拼 JSON 行（保序） |
| watch_diff | 75 | 37 | 2.03× | 2.16× | 样板、逐键分支 |
| text_extract | 57 | 20 | 2.85× | 3.25× | 无推导式、rstrip 手写、样板 |
| proc_orchestrate | 60 | 23 | 2.61× | 2.48× | 每命令声明 cap、exit 检查手写 |

合计 533 vs 250 行，**2.13×**（第 1 轮 4.21×、第 2 轮
2.58×）。proc_orchestrate 行数微涨是改用 run_with stdin
演示新能力（注释 + 调用形），不是能力回退。剩余差距构成：
program/caps/budget 样板每场景约 10 行（合计约 80/533，
Python import 约 24/250；扣样板约 2.00×）、无推导式/lambda、
str.format 参数须逐个 .str（无插值）、sort_by 键表手建、
Json 树 put 链。

## 输项与剩余缺口（如实记根因）

- **长批处理内存**：arena 不回收 + mem_mb 按累计分配计
  （v1.0 定版语义），1M 行日志需 mem_mb 1024–2048、慢于
  Python 约 3×。根因是 split 拷贝量 × 不回收；流式/分块
  API 或回收式 arena 都是大改，未做。
- **fetch 的 DOTALL 懒惰捕获**：`.` 不匹配 \n、无 DOTALL
  标志、懒惰量词被忽略（leftmost-longest），
  `<tr>(.*?)</tr>` 式抽取仍不可用，场景继续 split 抽行。
- **Unicode 按字节**：len/slice/lower 均字节/ASCII 语义，
  码点层未做。
- **proc 超时不可调、无并行**；env 继承保留（编译器调 cc
  需要 PATH/HOME），只拒覆盖危险键。
- **record update、字符串插值、glob/递归 helper、哈希/
  编码、sleep/单调时钟、Bytes/stdin 文档化**：本轮未做，
  场景未证明高频或成本高于收益。
- **float.round 与 Python round 语义不同**（half away vs
  banker's），api_merge 场景数值未踩 .005 边界；文档明示。
- **caps 声明为上限**的取舍不变（narrow 运行时收窄）。

验证（2026-12-20 本机）：`make test` 321 PASS 无 FAIL
（含 m12 stdlib/proc 双后端、err_undefined_module/
err_for_nonlist、scenarios stdout 逐字一致）；`make
selfhost` full A/B 与 CI 结果见提交记录。

# 第 4 轮（2026-12-20）：dogfood 真实工作流迁移

前三轮是合成场景；本轮把两个现行真实胶水任务（程序与数据
留在本地、不进仓库，本节只记通解结论）迁到 Moulang，与惯用
Python 双胞胎同输入同输出实测：(A) 定时抓取公开价格表页面
→ Markdown 报告 + 跨运行历史日志（离线快照与 live 两种
模式）；(B) 只读汇总一份持续追加的中文练习日志（约 67KB：
条目/反馈/教训计数、按月分布、最长行）。

## 结果

| 任务 | Moulang 行 | Python 行 | 比 | stdout | 时间（中位） |
|---|---|---|---|---|---|
| A 抓取+报告+历史 | 124（旧版同任务 180） | 70 | 1.77× | 离线逐字一致 | 2.5 ms vs 83.2 ms |
| B 日志只读汇总 | 71 | 29 | 2.45× | 逐字一致 | 2.0 ms vs 41.4 ms |

- A 的解析/报告/历史段完全可替代：net.request 请求头、
  re.find_captures 抽单元格、append 历史跨运行累积、
  time.format 时间戳都无摩擦；旧版手写扫描器被新能力
  压掉约三分之一行数。权限面：net 单 host、io 单目录、
  budget 封顶，越界探针 `E_CAP_001` 带 scope/expected；
  Python 全权限靠自律。错误注入（页面行标签改坏）：
  Moulang exit 1 单行 JSON 带标签名（自造 Err 无位置，
  已知），Python 一行人话靠手写处理。
- **A 的 live 抓取段失败，且是本轮最重要发现**：运行环境
  是 fake-IP DNS + 代理出口（公共域名解析到 198.18.0.0/15
  基准段），net 的 DNS 私网防护按设计拒绝（`E_CAP_001`），
  运行时 `--noproxy "*"` 也不走代理 env；同机 Python 经
  代理 env 抓取成功、数值与快照一致。即 net 能力在
  「代理出口沙箱」这一 agent 常见形态里整段不可用，前三轮
  本地 server 探针测不到。绕法 `proc.allow("curl")` 能跑
  但放弃作用域复查。正解是显式代理能力（声明经代理、
  逐跳查 scope、TLS 按 hostname、代理侧解析跳过本地
  DNS 检查）——能力形状变更 + 安全审计，大缺口记录，
  本轮不仓促弱化防护。SPEC 已知边界已同步。
- B 全程无摩擦，行数差构成与第 3 轮结论一致：program/caps
  样板约 10 行、计数器显式声明 vs 生成器表达式、str.format
  参数逐个 `.str`。权限面是单个 io.read 文件 cap +
  `net_bytes: 0`；文件缺失时 `E_IO_002` 带位置与 fix_hint，
  Python 是 traceback。Unicode 字节语义真实咬人：中文日志
  最长行 Moulang 报字节数，Python 惯用 `len()` 是字符数，
  对齐须显式 encode；「字数」类指标在 Moulang 要手数。
- time.format 只有 UTC：本地时区报告时间戳只能标 UTC 或
  手加偏移（日期进位自负），小缺口记录。
- 两程序 asm 后端输出与 C 后端逐字一致（时间戳行归一）。

## 结论

离线/本地文件类真实胶水（解析、报告、日志汇总、历史追加）
已可日常 dogfood：输出逐字一致、快 20–30×、权限面一处
可审计，代价是约 1.8–2.5× 行数。网络类胶水的阻塞项从
「能力形状」（第 2 轮已补齐）变成「出口形态」：代理/fake-IP
环境支持是下一轮 net 工作的第一优先级，排在任何新语法
之前；其余剩余缺口（Unicode 码点、时区、插值、内存回收）
维持第 3 轮排序。

# 第 5 轮（2026-12-20）：修 dogfood 暴露的最大缺口

第 4 轮结论：离线胶水已可 dogfood，网络胶水阻塞在出口形态。
本轮修该最大缺口 + 两个小件，均为加法：

## net 显式代理出口

设计：出口形态进 caps 声明，默认直连不变。
`net.allow_via_proxy("host", "http://proxy:3128")` 代理是源码
字面量，args/env 改不了；`net.allow_via_env_proxy("host")` 是
源码显式把代理选择委托给环境运营方，只读固定变量名
（https_proxy/HTTPS_PROXY/all_proxy/ALL_PROXY，http 目标不读
大写 HTTP_PROXY）。安全边界（全文 SPEC 运行时行为）：

- 逐跳（含重定向）不变：scheme http/https、目标 userinfo 拒绝、
  host 在声明 scope 内、请求头校验、net_bytes/@limit 计量；
  TLS 经 CONNECT 按目标 hostname 校验（SNI/证书名是源站的）。
- fail-closed：env 代理未设置/形式非法（socks、带路径等）
  `E_NET_001`、字面量代理非法 `E_CAP_001`，绝不回退直连；
  `NO_PROXY` 不能绕开声明代理；curl 子进程 env 清除代理与
  CA 覆盖变量，环境不能在声明能力背后弱化 TLS。
- 唯一跳过本地 DNS 私网检查与 `--resolve` 固定：代理模式下
  目标由代理解析，fake-IP 本地答案证明不了代理连到哪里。
  信任转移给代理运营方（解析/路由、明文 http 可见、https
  CONNECT 元数据可见；无系统信任 CA 伪造不了源站 TLS），
  声明 via-proxy 即在 program 块声明这份信任。
- 代理 URL 永不进诊断（scope 展示只有 host）；narrow 只收窄
  host、原样保留出口形态，收窄值改不了代理。

回归 `tests/run_m13_net_proxy.sh`（本地 origin + 带认证代理
A + 代理 B + 自签 TLS origin；目标 host 本地不可解析，只有
声明代理能到达）：POST/请求头、scope 内重定向跟随、scope 外
与 file:// 重定向拒绝（代理日志证明越界跳从未发出）、
userinfo/scheme 拒绝、字面量代理忽略 env（env 指 B、请求
落 A）、env 缺失/非法 fail-closed 且无请求发出、NO_PROXY
不绕行、直连 cap 不受代理 env 影响、narrow 保留出口、
CONNECT 到 scope host 且自签证书 TLS 校验失败、诊断不含
代理凭据。双后端。

live 实测（第 4 轮任务 A 程序本地改一行 cap 为
allow_via_env_proxy、时间戳改 format_offset CST，特解程序
不进仓库）：在 fake-IP + 代理出口沙箱里 live 抓取成功，
数值与离线快照逐项一致（1TB avg 335.13 / 512GB 206.88 /
256GB 156.50 / wafer512 10.07），报告与历史日志正常落盘。
第 4 轮「抓取段整段不可用」关闭。

## 小件

- `time.format_offset/parse_offset(epoch/s, fmt, offset_minutes)`：
  固定偏移（480=CST），日/月/年/闰日进位精确，clamp ±24h，
  无时区库/夏令时。报告时间戳不再只能标 UTC。
- `str.char_len/char_slice`：Unicode 码点计数/切片（中文日志
  字数、不切碎字符的截断）；字节语义保留为主语义并文档化
  区别（.len/slice/find/pad 仍字节）；非法 UTF-8 逐字节一单位；
  无 grapheme 合并。

回归 `tests/m13_stdlib.mou` 双后端（进位双向、闰日、子小时
偏移、epoch 前、clamp、parse 往返 -720..+840、CJK/emoji/
组合记号/非法字节）。

## 剩余缺口

代理只支持 http/https（无 socks/PAC/代理链）、认证只靠 URL
userinfo、无 mTLS；time 无时区库/DST；Unicode 无 grapheme
与非 ASCII 大小写折叠。其余维持第 3 轮排序：内存回收
（长批处理累计分配）、字符串插值、record update、glob/
递归 helper、哈希/编码、sleep/单调时钟、proc 超时可调/
并行、err.make 无位置。

## 第 6 轮：流式读写 + 原子写/文件锁（2026-12-20）

场景程序 `scenarios/stream_log.{mou,py}`（与 log_batch 同
输入同输出，mem_mb 64→16，报告 write_atomic 落盘），接入
run_scenarios.sh。探针证据（合成数据，不进仓库）：

- 1M 行日志（200 文件×5000 行，67MB）整文件版：C 后端
  17.5s、峰值 RSS 2130MiB；Python 逐行 2.62s/13.2MiB。
  200k 行归因：read+split 93ms/73MiB；+slice/持久化 bump
  336ms/268MiB（约 1KB/行，treap 路径拷贝）；+trim/
  re.captures 2.53s/224MiB（约 12.6µs/行）；全量
  3.19s/428MiB。结论：流式 reader 必须配套借用视图、
  slice 视图化、原地计数、scratch 计量修正、re 缓冲复用。
- 原子/锁缺位：write_atomic/lock 编译期 E_SEMA_006；
  报告先截断后 append 20000 行，80ms SIGKILL 只剩
  5280/20001 行、旧报告消失；两进程同写交错撕裂丢行
  （39967 行混杂、半行碎片）。
- 权限洞：目录 write 经作用域内符号链接写到作用域外
  成功。本轮修复并带负面测试（write/append/open_writer/
  lock 符号链接逃逸全拒，atomic 替换链接不跟随）。

补能力与回归见 CHANGELOG 未发布 1.2；`tests/run_m14.sh`
覆盖双后端自检、崩溃 return/exit/panic/SIGKILL、多进程
lock+atomic 计数、跨进程 flock、输入大于 mem 预算的
流式运行。复测数字见 BENCH.md 第 6 轮节（含仍输的
逐行 re.captures 形态）。

## 第 7 轮：net 重试/退避/限速 + 分页迭代（2026-12-20）

场景程序 `tests/m15_net_session.mou` + 本地合成服务
`tests/run_m15.sh`（离线、127.0.0.1，双后端；net 场景
不进 run_scenarios.sh 的 fixture 对照，沿 m11/m13 的
本地服务回归形态）。探针证据：`clock.now_ms/sleep_ms`、
`net.open_session` 编译期 E_SEMA_006；手写重试循环无
sleep 只能忙等（烧 cpu_ms）或秒粒度轮询，限速不可
强制；分页手滚无环路/页数保护。附带发现
`Option<Response>` 无 fallback 可构造、option.or 写不出。

补能力（CHANGELOG 未发布 1.2 第 7 轮）：NetSession
（限速开始间隔、指数退避+等抖动、Retry-After、deadline；
attempt 扣 @limit/net_bytes，超预算 E_BUDGET fail-closed）、
Pager 游标/页码两形态（max_pages/max_bytes 预算、游标
环路拒绝）、clock.now_ms/sleep_ms、option.unwrap。
实测（双后端一致）：flaky 500/500/200 成功且退避等待
约 370ms（下限 225ms）；断连重试成功；Retry-After 1s
实等约 1020ms；限速 250ms×3 请求总耗时约 510ms；
三页游标拼全 sum=15（含特殊字符游标百分号编码）、
页码拼全 sum=60、游标环路 E_NET_003、max_pages/
max_bytes/deadline/@limit/net_bytes 超限均 E_BUDGET。
剩余：Link 头游标、连接复用、并发（明确不做）。

## 第 8 轮：哈希/编码 + glob/目录递归（2026-12-20）

探针证据：`hash.sha256`/`enc.base64_encode`/`enc.url_encode`
编译期 E_SEMA_001（fix_hint 列出现有模块表、无 hash/enc），
`caps.inp.glob("**/*.log", 100)` 与 `caps.inp.walk(".", 8, 1000)`
E_SEMA_006。此前形态：下载校验靠 proc 调外部 sha256sum
（proc_orchestrate 场景即如此，多声明一个 proc cap 且要
落临时文件），URL query 百分号转义手写，递归找文件靠
list_dir+stat 手滚——stat 跟随符号链接，链接环路/指向
作用域外的目录都会被手滚递归跟进去，无深度/条数预算。

补能力（CHANGELOG 未发布 1.2 第 8 轮）：hash（sha256/
sha1/md5 hex 摘要、hmac_sha256/hmac_sha1 签名）、enc
（base64/base64url/hex/url 编解码，严格解码 E_ENC_001）、
glob.match（分量语义 + `**` 整分量，E_GLOB_001）、
IoReadDir.walk（深度搜索界 + 条数预算 E_BUDGET、符号
链接只列不跟、fd realpath 复查 + O_NOFOLLOW 下钻）。
回归：`tests/m16_stdlib.mou` 标准向量（FIPS 180-4、
RFC 1321/2104/2202/4231/4648、56 字节填充边界、百万
'a'、256 字节全值经 hex/base64/sha256）与负面表，
`tests/run_m16.sh` 双后端 + 链接逃逸 fixture（指外
链接起始 walk E_CAP_001、链接目录不下钻、预算/参数
负面）+ ASan 运行时 + E_ENC_001 诊断形状断言。
剩余：压缩/zip、SQLite 仍无（proc 绕）；Bytes 类型仍
无操作入口（二进制靠 Str 字节透明，本轮文档化）。

## v1.2.0 收尾复测（2026-12-20）

`sh scenarios/run_scenarios.sh` 全量重跑：原 8 场景
8/8 stdout 与 Python 逐字一致、退出码一致，行数
533 vs 250（2.13×，同第 3 轮定版——第 6–8 轮补
能力面不缩场景行数）；含 stream_log 共 9 场景 9/9，
621 vs 300（2.07×），file_organize 副作用与
watch_diff 历史 append 断言均过。第 6–8 轮新能力
（流式/原子/锁、重试限速/分页、hash/enc/glob/walk）
的证据在 tests/run_m14.sh、run_m15.sh、run_m16.sh
与 BENCH.md 第 6 轮节，不进 fixture 对照矩阵。
仍输项与愿意/不愿意替代结论见 DESIGN.md
「v1.2.0 收尾评估」。

## v1.3.0 复测（2026-12-21）

字符串插值落地后 9 场景报告拼装改 f-string（同输入
同输出对 Python 不变，run_scenarios 全过）：621→614 行，
2.07×→2.05×。行数收益小是因为报告段此前已用
str.format；插值的主要收益是可读性与少一层参数表。
record update 的证据在 bench logstats（改需求 diff
2.75×→2.0×，见 DESIGN.md v1.3.0 节）与
tests/m17_interp_update.mou。
