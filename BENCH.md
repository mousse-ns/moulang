# M7 实战对比 + 赛马实测（2026-12-20）


> 注（2026-12-20）：任务 A 已通解化为场景任务 fetch_report（合成 fixture、无具体网站/商品）。下文 M7–M9 数字为通解化前的历史口径，任务结构（抓取→解析三行价格+三行均价→写报告）不变；2026-12-20 通解化后 `--quick` 复跑（3 轮）：抓取报告离线 mou 1.4ms / py 80.9ms、本地抓取 10.2ms / 117.2ms，与历史口径一致；三任务等价断言全过。
定位验收：Moulang 说要替代 agent 日常的 Python 胶水脚本。M7 拿三个真实
任务同输入同输出各写一遍，再同机赛马。结论先说：**权限面、诊断、
启动与小任务上 Moulang 赢得干净；文本批处理与聚合的运行性能输得
很难看（日志任务慢 Python 68 倍），代码量约 2.5 倍，聚合在 10 倍
规模直接撞内存预算失败。** 输项全部定位到具体实现原因，逐项对应
M8 改善清单（DESIGN.md M7 节），M9 用同一脚本原样复测。

## 方法与复现

```sh
sh bench/run_bench.sh          # 离线全量，约 4 分钟，原始数据 bench/results/results.json
sh bench/run_bench.sh --quick  # 3 轮、跳过自举编译赛马
make test                     # 语言本身回归（M7 不改编译器/运行时）
```

- 机器：AMD EPYC 9D25（4 vCPU 可见），Linux 7.0.0-58-generic x86_64，
  Python 3.12.3，cc 13.3.0（-O2），GNU as 2.42。Moulang 为 M6 自举
  版 `mouc`（asm 后端构建），任务程序默认 asm 后端，C 后端作对照。
- 每项计时 7 轮新鲜进程取中位（下表同时给 min–max）；峰值内存为
  子进程 `wait4` 的 `ru_maxrss`，经 `bench/measure.c` 小 helper 测
  （本机无 `/usr/bin/time`；从 Python 直接测会把每个子进程的 RSS
  地板抬到 runner 自身的 ~17 MiB）。编译类 RSS 只算直接子进程
  （mouc 本体），它拉起的 as/ld/cc 子进程不计入；抓取任务的 curl
  子进程同理不计入。
- 页缓存是热的（构建与等价验证先跑过）：「启动」数是热缓存进程
  启动，不是冷缓存。真实网络抓取不进赛马（不可复现），用本地
  HTTP 服务（127.0.0.1:18765 托管同一 fixture）测端到端。
- 输入全部确定性生成（`bench/gen_inputs.py`，固定种子）：日志
  20 文件 × 2000 行 = 40000 行；API 拼装 200 用户 / 3000 订单
  JSONL；抓取报告用合成 fixture 页面 `bench/tasks/fetch_report/input.html`（2026-12-20 通解化；此前为真实页面快照，M7–M9 数字为历史口径，解析结构相同）。三任务两边 stdout 与报告
  文件逐字节一致才进入计时（脚本断言），kernel 四方输出一致。

## 三任务总览

代码行数口径：`wc -l` 全行（含注释空行）；括号内为非空非注释行。

| 任务 | Moulang | Python | 行数比 | 运行中位 mou / py | 谁赢 |
|---|---|---|---|---|---|
| A 抓取报告 bench/tasks/fetch_report/ | 190（164） | 101（81） | 1.9× | 18.1ms / 84.0ms（离线）；27.4 / 117.0ms（本地抓取） | 速度 mou，代码量 py |
| B 日志批处理 bench/tasks/logstats/ | 142（122） | 55（47） | 2.6× | 4341.5ms / 64.3ms | py 全面（68×） |
| C API 数据拼装 bench/tasks/api_merge/ | 170（148） | 69（60） | 2.5× | 296.1ms / 53.2ms | py（5.6×），且 mou 规模悬崖 |

### A. 抓取报告（抓价格表写报告）

同输入（离线 fixture / 本地 HTTP 两模式）、同输出（report.md + stdout）。
Moulang 版为单文件（历史版本由多文件程序内联而成）——import 不能
越出主文件目录树，bench 契约又是一边一文件，这本身就是一条摩擦：
**共享代码只能复制或同目录 import**，没有库路径概念。

权限面：Moulang 在 program 块一处声明全部权限，审计只看这 8 行——
net 只许 127.0.0.1 一个 host（通解化后无 live 站点）、读只许
bench/tasks/fetch_report 目录、写只许 bench/work/fetch_report 目录、stdout、args；
budget cpu 10s / mem 64MiB / net 1MiB，fetch 另有 `net @limit=3`。
Python 版没有任何声明：进程能读任意文件、连任意 host、起子进程，
权限面 = 运行用户的全部权限，审代码要通读全文找 open/urlopen/
subprocess 且无法保证没有藏起来的。

速度 mou 赢 4.3–4.6 倍，但要说清：这是启动成本主导的小任务
（输入 5KB），Python 的 84ms 里约 27ms 是解释器启动、其余是
urllib/re/pathlib 导入。解析逻辑本身两边都可忽略。峰值 RSS
mou 1.8MiB vs py 19.4MiB（抓取时 mou 本体 10.6MiB，curl 子进程
未计）。

改需求（加 Spread 列）：mou +3/-2 行，py +2/-2 行，接近平手。

### B. 批量日志分析

40,000 行日志统计错误码频次 Top 5。Moulang 输得最惨：4341.5ms vs
Python 64.3ms（**68 倍**），等价 C 只要 6.0ms（724 倍）；RSS
44.2MiB vs py 12.1MiB。C 后端同样 4339.4ms——不是后端问题。

原因已定位（归因探针，见下）：运行时 `mou_str_find` 在**每个字节
位置**调用一次预算检查 `mou_budget_checkpoint()`，后者每次调
`clock_gettime(CLOCK_PROCESS_CPUTIME_ID)`（非 vDSO 快速路径，
约 0.85µs/次）。逐行找 `\n` + 找 `level=ERROR` + 找 `code=`
合计约 500 万次检查 ≈ 4.2 秒。去掉 cpu_ms 预算字段后同一程序
100ms（43 倍提速），仍慢 Python 1.6 倍、慢 C 17 倍（逐行 slice
分配、arena 不回收、map.put 整表拷贝）。

代码摩擦：无 split/trim/contains，逐行逐字段靠 find+slice 手切；
无列目录能力，文件名只能按命名约定构造（`log-00.txt`…，Python
直接 glob）；无 sort-by-key，Top N 靠对 map.keys 的选择循环 +
used 集合。改需求（加 warn_lines）：mou +10/-3 行（Stats 结构体
加字段要改 6 处：定义、解包、构造 ×2、报告行），py +4/-0 行。

### C. API 数据拼装

两源 JSONL（users / orders）合并付费总额、阈值过滤、Top 10 排名。
输入形态本身就是让步：`json.*` 只是扁平键查找、没有 JSON 树解析，
真实 API 的嵌套数组载荷 Moulang 根本吃不下，只能要求上游预切成
一行一个扁平对象；Python 对两种形态都无所谓。

运行 296.1ms vs 53.2ms（5.6 倍），RSS 68.0MiB vs 12.3MiB（5.5 倍）
——200 用户/3000 订单的小数据吃 68MiB。规模探针（10 倍：
2000 用户/30000 订单）：**Moulang 直接失败**，1.26 秒后
`E_BUDGET mem_mb limit 512, used 536725469 bytes` 退出 3；
Python 0.134 秒正常出报告。原因：Map 是线性数组，get 是 O(n)
线性扫描，put 更新已有键整表拷贝（每项 144 字节：16 字节键 +
128 字节 MouVal），arena 分配永不回收——聚合 20000 次 put ×
拷贝 2048 项 ≈ 5.9GB 累计分配，512MiB 预算先爆。自然写法
（Map 当累加器，和 Python dict 一一对应）在中等规模就不可用，
这是标准库/运行时最严重的洞。绕法（编码成 Int 排序分组）存在
但那是把语言缺陷转嫁给每个 agent 程序。

代码摩擦：Map 键只能 Str，用户 id 要 `.str` 来回转；无 sort-by-key
排名靠选择循环；结构体 List 不能索引赋值，聚合只能平行 Map。
改需求（加 region 列）：mou +8/-3，py +5/-3。

## 诊断质量：同类错误注入

每任务注入三类同类错误（`bench/diag.py` 生成变体，原文存
bench/results/results.json）。Moulang 诊断为单行 JSON，Python 为
traceback（下引末行，全文在 results.json）。

### 未授权访问（host / 路径越界）

| 注入 | Moulang | Python |
|---|---|---|
| 抓取报告 改抓 127.0.0.2（未声明 host） | 退出 1，请求未发出：`{"code":"E_CAP_001",...,"message":"host not in capability scope '127.0.0.1'",...}` | 真的发起了连接，运行时失败：`http.client.RemoteDisconnected: Remote end closed connection without response`（无任何策略概念） |
| 日志改读 `../secret.txt` | 退出 1，未开文件：`E_CAP_001 "path escapes the io.read_dir directory scope"` | **退出 0，静默读成功**，报告里出现 `- SECRET: 60` |
| API 改读 `../secret.txt` 当 users | 退出 1，同上 E_CAP_001 | **退出 0，静默读成功**，users: 1（SECRET 用户），排名全是 `?` |

这是 Moulang 最核心的胜场：越界在发生前被拦，Python 连「越界」
这个概念都没有，读到什么算什么。

### 类型错误（同位置注入）

Moulang 三任务均在**编译期**拦截，带文件/行/列/期望类型/修复
提示，程序根本不运行，例如：
`{"code":"E_SEMA_002","file":"bench/work/diag/fetch_report_type/task.mou","line":164,"col":3,"message":"initializer: expected Int, found Str","expected":"Int","fix_hint":"convert explicitly; Moulang has no implicit conversions (e.g. number to Str via .str)",...}`

Python 三任务均在**运行期**抛 traceback，定位其实不差
（文件/行/插入符）：`TypeError: unsupported operand type(s) for +: 'int' and 'str'`。
差距不在定位质量，在时机与覆盖：Python 只在执行到那一行时才
发现，未走到的分支里的类型错可以长期潜伏，且发现时程序可能
已产生副作用（写了半个报告）；Moulang 全程序静态检查，agent
拿到 JSON 按 code 修，不用解析散文。

### 超预算 / 超限

Moulang 缩小声明即强制：抓取报告 `net_bytes: 10` 抓取返回
`E_BUDGET "net budget exceeded: net_bytes limit 10, used 4096"`
退出 1；日志/API `cpu_ms: 1` 结构化 panic
`E_BUDGET "cpu budget exceeded: cpu_ms limit 1, used 2"` 退出 3。
Python **没有等价旋钮**：同一程序原样运行全部退出 0 正常完成——
要得到同等保护得手写计数/定时/限流代码且每处都要写对，默认
状态是无保护（无限重试、无限下载、跑满 CPU 都不会被拦）。

### 编译期独有拦截（Python 无对应物）

- 删掉 fetch_page 的 `effects [net @limit=3]`：
  `E_SEMA_004 "effect 'net' required by Net.get is not declared in fetch_page"`，
  带传播链 `chain: "fetch_page -> Net.get (missing effect net)"`
  与 fix_hint。
- 引用未声明能力 `caps.net_evil`：
  `E_SEMA_006 "capability 'net_evil' is not declared in caps block"`，
  candidates 给出 `["net_live","net_local"]`。

### 诊断的输项（如实记）

运行时诊断定位弱：E_CAP_001 / E_BUDGET 的 `file` 为 `""`、
line/col 为 0、`fix_hint` 为空——agent 只知道「越界了」，
不知道哪一行、试图访问什么。host 消息
`"host not in capability scope '127.0.0.1'"` 引的是声明的 scope
而非尝试的 127.0.0.2，容易误读。编译期诊断的质量没有延续到
运行时，这是 M8 要补的（见 DESIGN.md）。

## 赛马原始数据（7 轮中位，min–max，峰值 RSS）

### 运行

| 项目 | 中位 | min–max | 峰值 RSS |
|---|---|---|---|
| 抓取报告 离线 mou(asm) | 18.1ms | 17.6–27.9ms | 1.8MiB |
| 抓取报告 离线 py | 84.0ms | 80.8–90.0ms | 19.4MiB |
| 抓取报告 本地抓取 mou(asm) | 27.4ms | 26.8–28.5ms | 10.6MiB* |
| 抓取报告 本地抓取 py | 117.0ms | 114.7–121.8ms | 21.5MiB |
| 日志 40k 行 mou(asm) | 4341.5ms | 4279.0–4458.6ms | 44.2MiB |
| 日志 40k 行 mou(C 后端) | 4339.4ms | 4273.2–4352.6ms | 41.6MiB |
| 日志 40k 行 py | 64.3ms | 59.0–68.5ms | 12.1MiB |
| 日志 40k 行 C -O2 | 6.0ms | 5.8–7.8ms | 1.7MiB |
| API 拼装 mou(asm) | 296.1ms | 224.0–336.3ms | 68.0MiB |
| API 拼装 py | 53.2ms | 52.1–61.6ms | 12.3MiB |
| kernel 2M 迭代 mou(asm) | 2354.5ms | 2224.9–2580.4ms | 1.5MiB |
| kernel 2M 迭代 mou(C 后端) | 1710.3ms | 1663.1–1763.1ms | 1.6MiB |
| kernel 2M 迭代 py | 432.4ms | 413.2–442.7ms | 10.1MiB |
| kernel 2M 迭代 C -O2 | 16.3ms | 16.0–16.8ms | 1.5MiB |
| 启动 kernel n=0 mou(asm) | 1.1ms | 1.0–1.3ms | 1.6MiB |
| 启动 kernel n=0 py | 26.5ms | 25.3–28.8ms | 10.2MiB |
| 启动 kernel n=0 C | 1.3ms | 1.0–1.5ms | 1.6MiB |

\* curl 子进程 RSS 未计入。kernel 为整数哈希循环
`x=(x*1103515245+12345)%2147483647`，三方同算法（bench/kernel/）。

读数：纯计算循环 Moulang asm 慢 Python 5.4 倍、慢 C 144 倍；
C 后端慢 Python 4.0 倍、慢 C 105 倍。启动 mou 与 C 同级、
快 Python 24 倍——小任务赢、大循环输，分界在工作量。

### 归因探针（同一程序去掉 cpu_ms 预算字段，3 轮中位）

| 项目 | 有 cpu 预算 | 无 cpu 预算 | 预算检查代价 |
|---|---|---|---|
| 日志 mou(asm) | 4341.5ms | 100ms | 43 倍 |
| kernel mou(asm) | 2354.5ms | 573ms | 4.1 倍 |
| kernel mou(C 后端) | 1710.3ms | 21ms | 81 倍 |

结论：预算检查点密度是第一性能杀手（while 每轮、str.find 每
字节、sort 每合并步都调 clock_gettime）。去掉后 C 后端 kernel
21ms 已接近 C 的 16.3ms——语言/代码生成本身不慢；asm 后端
573ms 仍慢 Python（432ms），是 128 字节 MouVal 装箱拷贝 +
无寄存器分配的代价。日志无预算 100ms 仍慢 Python 1.6 倍，
余下是逐行分配与 map 拷贝。

### 编译

| 项目 | 中位 | min–max | 峰值 RSS（直接子进程） |
|---|---|---|---|
| mouc asm 编 logstats.mou（142 行，中等程序） | 213.1ms | 210.7–260.1ms | 18.5MiB |
| cc -O2 编等价 logstats task.c（74 行） | 114.8ms | 111.8–121.1ms | 27.6MiB |
| mouc C 后端编 logstats.mou（含 cc） | 1543.4ms | 1474.3–1796.9ms | 48.7MiB |
| mouc asm 编 kernel.mou | 142.1ms | 140.8–145.3ms | 8.5MiB |
| cc -O2 编 kernel.c | 67.4ms | 66.5–70.4ms | 24.1MiB |
| mouc asm 编 selfhost 自身（6801 行 Moulang） | 10941.1ms | 10693.5–11873.6ms | **1338.9MiB** |
| cc -O2 编 bootstrap/main.c（4468 行等价 C 编译器） | 2889.0ms | 2850.9–3000.6ms | 76.2MiB |

读数：中等程序 mouc asm 编译慢 cc 1.9 倍，可接受；C 后端
13.4 倍，因为每次 build 都把 runtime/mou_rt.c（1528 行）从源码
重编一遍而不是链预编译对象——纯浪费，M8 修。编译器编自身
慢 cc 编等价 C 版 3.8 倍，且峰值 RSS **1.34GiB**（cc 版
76MiB，17.6 倍）：编译器本体也是 Moulang 程序，arena 不回收 +
Map 线性拷贝的代价在它身上放大到极致。自举证明了表达力，
也把运行时缺陷量了出来。

### 二进制体积

| 产物 | 字节 |
|---|---|
| 抓取报告 task_mou (asm) / (C 后端) | 94,448 / 94,864 |
| 日志 task_mou (asm) / 等价 C | 85,944 / 16,648 |
| API task_mou (asm) | 90,136 |
| kernel_mou (asm) / (C 后端) / C | 77,600 / 82,160 / 16,016 |
| mouc（selfhost，asm 构建） | 1,025,800 |
| bootstrap mouc（cc 编 C 版） | 148,672 |
| python3 解释器本体（不含标准库） | 8,020,928 |

任务二进制约 86–94KB，是等价 C 的约 5 倍（整个运行时静态链入、
未 strip；strip 后日志版 76,056 字节）。但部署形态赢 Python：
单个自包含二进制 vs 8MB 解释器 + 标准库 + 脚本。mouc 本体
1.0MB vs C 版 149KB（6.9 倍），asm 装箱代码膨胀。

## 结论：赢在哪、输在哪、为什么

**赢（设计目标达成）：**
1. 权限面：caps 一处声明、全程序审计；未授权 host/路径在发生前
   拦截，Python 静默放行（实测读出 SECRET）。效应与能力在编译期
   检查，带传播链与候选名。
2. 诊断时机：类型错编译期全程序拦截 + JSON 稳定错误码 + fix_hint；
   预算是声明式强制，Python 无等价物、默认无保护。
3. 启动与小任务：1.1ms 启动（Python 24 倍），抓取报告 这类抓取写报告
   的典型 agent 任务端到端快 4 倍多，RSS 小一个数量级，单二进制
   部署。

**输（按严重度）：**
1. 文本批处理性能：日志任务慢 Python 68 倍。主因预算检查点密度
   （str.find 逐字节 clock_gettime），次因逐行分配/arena/map 拷贝。
2. 聚合规模悬崖：Map 线性数组 + put 整表拷贝 + arena 不回收，
   10 倍规模撞 512MiB 预算失败；编译器编自身 RSS 1.34GiB 同源。
3. 纯计算：asm 后端慢 Python 5.4 倍（装箱拷贝），C 后端去掉预算
   检查后接近 C——后端差距是实现问题不是语言问题。
4. 代码量 1.9–2.6 倍、改需求 diff 更大：无 split/trim/contains、
   无列目录、无 JSON 树、无 sort-by-key、无 match/if-let、
   结构体加字段多处涟漪。agent 写代码的 token 成本与人审成本
   都按这个倍数涨。
5. 编译速度：中等程序 1.9 倍于 cc 可接受；C 后端每次重编运行时
   是纯浪费；自举编译 10.9 秒 / 1.34GiB。
6. 运行时诊断定位弱（file/line 空、fix_hint 空、host 消息误导），
   与编译期诊断的质量落差明显。
7. 二进制体积约 5 倍于等价 C（对 Python 部署仍赢）。

一句话：**安全与可检查性这条定位是真的，性能与标准库还撑不起
「替代 Python 胶水」的日常量级**——小抓取任务已经可以换，
批处理与聚合在 M8 修完前不要换。M8 改善逐项对应上表输项，
M9 同任务同脚本原样复测，目标值写在 DESIGN.md M7 节。

## M8 复测（2026-12-20，--quick 3 轮中位；M7 原始数据不改）

bench 三任务已用 M8 新标准库重写（功能等价、同输入同输出，
等价断言全过；diag/mod patch 已同步 bench/diag.py）。
M8 版行数（wc -l）：抓取报告 mou 162 vs py 101（1.60×，M7 190/101）；
日志 98 vs 55（1.78×，M7 142/55）；API 123 vs 69（1.78×，
M7 170/69）；kernel 32 vs 19。

| 项 | M7 mou | M8 mou | M8 py | 目标 |
|---|---|---|---|---|
| 日志运行 | 4341.5ms | 48.2ms | 63.8ms | ≤320ms ✓ |
| kernel asm | 2354.5ms | 30.8ms | 420.4ms | ≤432ms ✓ |
| kernel C 后端 | 1710.3ms | 22.3ms | — | ≤100ms ✓ |
| API 常规 | 296.1ms | 18.6ms | 55.9ms | — |
| API 10× | 撞预算失败 | 143–234ms/83.9MiB 完成 | 134ms | ≤500ms/128MiB ✓ |
| 抓取报告 离线/本地 | 18.1/27.4ms | 1.4/10.9ms | 84.3/123.6ms | — |
| mouc C 后端编 logstats | 1543.4ms | 237.5ms | — | ≤400ms ✓ |
| mouc 编自身 | 10941.1ms/1338.9MiB | ~1.5s/387.6MiB | cc 版 2967.9ms | ≤5.8s ✓ / RSS ≤256MiB ✗ |
| 任务二进制 | 78–94KB | 27–60KB | — | ≤64KB ✓ |
| mouc 体积 | 1,025,800B | 985,288B | — | ≤768KB ✗ |
| 改需求 diff 比 | — | 抓取报告 1.25×/API 1.38×/日志 2.75× | — | ≤1.5×（日志 ✗） |

运行时诊断注入（M8）：unauthorized 三例均带 file/line/col、
尝试值+scope、非空 fix_hint。DNS rebinding：localhost scope
解析到 ::1 被拦（E_CAP_001），127.0.0.1 字面量 scope 本地
抓取正常。未达成项原因见 DESIGN.md M8 节。

## M9 复测（2026-12-20，全量 7 轮中位；M7 原始数据与 M8 quick 节不改）

同一套任务、同一输入、同一脚本原样重跑：`sh bench/run_bench.sh`
（非 --quick，7 轮新鲜进程取中位，含自举编译赛马；等价断言
三任务 stdout+报告逐字节一致、kernel 四方一致、抓取报告 本地抓取
一致，全部通过后才计时）。原始数据 `bench/results/results.json`
（gitignore，不入仓；本节数字均出自该文件，补充探针单独标注）。
脚本口径未改、未修 bug（本轮未发现脚本 bug）；任务代码即 M8
重写版，M9 未再改任务代码美化数据。

环境与 M7 同机同口径：AMD EPYC 9D25（4 vCPU 可见），Linux
7.0.0-58-generic x86_64，Python 3.12.3，cc 13.3.0（-O2），
GNU as 2.42；页缓存热；RSS 为 `wait4` ru_maxrss（measure.c
helper），编译类只算直接子进程，抓取报告 抓取 curl 子进程不计。
与 M7 的唯一环境差异：无（同一 VM、同一版本组合）。M8 列为
--quick 3 轮中位（自举编译赛马被跳过，标 —），只作中间参照，
判定以 M9 全量为准。

一句话结论：**M7 输的性能项全部赢回且反超 Python；剩下没
赢回的是内存回收（日志 RSS、mouc 自编 RSS）、mouc 体积、
结构体改需求 diff 与运行时诊断 `expected` 为空——三项半，
根因集中在 arena 永不回收与结构体线程化，不是速度。**

### 三任务：行数 / 运行 / RSS（M7 → M8 quick → M9 全量）

行数 `wc -l` 全行（括号非空非注释）；运行为中位 ms；RSS 为
峰值 MiB（mou / py）。

| 任务 | 行数 mou（py） | 行数比 | 运行 mou M7→M8→M9 | M9 py | RSS mou M7→M9 / M9 py |
|---|---|---|---|---|---|
| A 抓取报告 离线 | 190→162（101） | 1.88×→**1.60×**（142/81） | 18.1→1.4→**1.3** | 82.1 | 1.8→1.8 / 19.4 |
| A 抓取报告 本地抓取 | 同上 | 同上 | 27.4→10.9→**10.2** | 113.7 | 10.6→10.7* / 21.5 |
| B 日志 40k 行 | 142→98（55） | 2.58×→**1.78×**（88/47） | 4341.5→48.2→**47.2** | 58.4 | 44.2→33.7 / 12.1 |
| B 日志 C 后端 | 同上 | 同上 | 4339.4→43.5→**37.5** | —（等价 C 5.9） | 41.6→31.4 / C 1.7 |
| C API 拼装 | 170→123（69） | 2.46×→**1.78×**（110/60） | 296.1→18.6→**13.4** | 51.4 | 68.0→9.0 / 12.3 |
| C API 10× 规模 | 同上 | 同上 | 撞 512MiB 预算失败→完成→**完成** | 134（单次） | 见下 |
| kernel 2M asm | 32（19） | 1.68× | 2354.5→30.8→**30.9** | 424.4 | 1.5→1.6 / 10.1 |
| kernel 2M C 后端 | 同上 | 同上 | 1710.3→22.3→**22.4** | —（C 16.3） | 1.6→1.6 / C 1.6 |
| 启动 n=0 asm | — | — | 1.1→1.1→**1.1** | 25.7（C 1.0） | 1.6→1.5 / 10.2 |

\* curl 子进程 RSS 未计入（与 M7 同口径）。

读数：

- 日志任务 M7 慢 Python 68 倍 → M9 **快 Python 1.24 倍**
  （47.2 vs 58.4ms），自身提速 92 倍；但仍慢等价 C 8.0 倍
  （5.9ms），RSS 33.7MiB 是 Python 12.1MiB 的 **2.8 倍**
  （M7 44.2，只降了四分之一）——速度赢回、内存没赢回。
- API 常规 296.1→13.4ms（22 倍），快 Python 3.8 倍，RSS
  68.0→9.0MiB 已低于 Python 12.3MiB。10× 规模（2000 用户/
  30000 订单）M7 撞预算失败，M9 bench 单次探针 228ms 完成
  （py 134ms）；补充探针（同输入同 measure helper，7 轮中位，
  非 bench 脚本口径）：mou **161ms / RSS 81.9MiB**，py
  134ms / 17.1MiB。mou 墙钟双峰（135–267ms，arena 大块
  分配/页故障抖动），中位仍慢 py 1.2 倍、RSS 4.8 倍。
- 抓取报告 离线 1.3ms 快 py 63 倍、本地抓取端到端 10.2ms 快
  py 11 倍（M7 为 4.3–4.6 倍）；启动 1.1ms 与 C 同级、
  快 py 23 倍，与 M7 一致（本来就赢，未回退）。
- kernel asm 2354.5→30.9ms（76 倍），快 py 13.7 倍，慢 C
  1.9 倍；C 后端 22.4ms 慢 C 1.4 倍。归因探针（去 cpu_ms
  预算，3 轮中位）：kernel asm 29ms、日志 45ms、kernel C
  后端 22ms——预算检查开销已从 M7 的 43×/4.1×/81× 压到
  约 5% 以内，摊销语义没有吃掉性能。
- 代码量三任务 1.60/1.78/1.78×，全部 ≤1.8× 目标内，但
  仍是实打实的 1.6–1.8 倍（agent token 与人审成本照此涨）；
  抓取报告 任务仍是单文件内联解析代码（bench 一边一文件契约 +
  import 不越主文件目录树），无库路径的摩擦 M9 未变。

### 编译耗时与二进制体积

| 项目 | M7 | M8 quick | M9 全量 | 对照 |
|---|---|---|---|---|
| mouc asm 编 logstats（98 行） | 213.1ms / 18.5MiB | 142.1 / 8.8 | **140.6ms / 8.8MiB** | cc 编等价 C 110.4ms / 27.6MiB |
| mouc C 后端编 logstats（含 cc） | 1543.4ms / 48.7MiB | 237.5 / 29.4 | **233.3ms / 29.4MiB** | 目标 ≤400ms ✓ |
| mouc asm 编 kernel | 142.1ms / 8.5MiB | 132.1 / 9.1 | **130.4ms / 8.9MiB** | cc 编 kernel.c 66.3ms / 24.1MiB |
| mouc 编自身（selfhost，6801 行口径） | 10941.1ms / 1338.9MiB | —（quick 跳过；探针约 1.5s） | **1633.8ms / 378.5MiB** | cc 编 bootstrap/main.c 2905.3ms / 79.1MiB |
| 任务二进制 asm（抓取报告/日志/API/kernel） | 94,448/85,944/90,136/77,600B | 59,584/47,168/59,448/26,600B | **同 M8** | 等价 C 16,648/16,016B |
| mouc 本体 | 1,025,800B | 985,288B | **985,288B（962KiB）** | bootstrap C 版 153,048B；python3 8,020,928B |

读数：中等程序 mouc asm 编译 140.6ms，慢 cc 1.27 倍
（M7 1.9 倍；其中约 130ms 是固定开销——编 32 行 kernel
也要 130.4ms，启动+运行时链接主导，小程序编译不便宜）。
C 后端 1543.4→233.3ms（6.6 倍，链预编译 runtime.o 生效）。
自举编译 10941.1→1633.8ms（6.7 倍），**已快于 cc 编等价
C 编译器 1.78 倍**；但峰值 RSS 378.5MiB 仍是 cc 版
79.1MiB 的 4.8 倍、目标 256MiB 的 1.48 倍。（注：M8 节
写的 387.6MiB 与本轮原始 median_peak_rss_kb=387,608 恰好
同量级，疑为 KB 误标 MiB；按 KiB→MiB 正确换算本轮为
378.5MiB。无论哪种口径都 >256MiB，未达判定不变。）
任务二进制全部 ≤64KB 目标内（最大 抓取报告 59,584B），约为
等价 C 的 2.8–3.6 倍（M7 约 5 倍）；mouc 985,288B 距
768KiB 目标还差 198,856B（超 25%），是 bootstrap C 版
的 6.4 倍，对 Python 8MB 解释器部署仍赢。

### 诊断注入（11 例，与 M7 同注入）

| 注入 | M9 Moulang | M9 Python | vs M7 |
|---|---|---|---|
| 抓取报告 抓未声明 host 127.0.0.2 | 退出 1，E_CAP_001 带 file/line94/col21、尝试 host+URL+声明 scope、fix_hint 非空，请求未发出 | 真发连接，RemoteDisconnected | M7 运行时诊断 file/line 空、消息只引 scope——已补齐 |
| 日志/API 读 `../secret.txt` | 退出 1，E_CAP_001 带位置、尝试路径+scope、fix_hint，未开文件 | **退出 0 静默读成功**（SECRET 进报告） | 拦截不变，定位补齐 |
| 三任务类型错误 | 编译期 E_SEMA_002，expected="Int"、fix_hint、文件/行/列，程序不运行 | 运行期 TypeError traceback | 不变（本来就赢） |
| 抓取报告 net_bytes:10 / 日志·API cpu_ms:1 | E_BUDGET 带位置+fix_hint，退出 1/3 | 无等价旋钮，全部退出 0 正常完成 | 定位补齐 |
| 删 effects [net] / 引用未声明能力 | 编译期 E_SEMA_004（expected="net"，带传播链）/ E_SEMA_006（expected="declared capability"，candidates） | 无对应物 | 不变 |
| DNS rebinding（localhost scope 解析到回环） | 被拦 E_CAP_001（make test 内 m8_dns_rebinding_blocked 本轮 PASS；127.0.0.1 字面量 scope 本地抓取正常） | 无概念 | M7 已知边界已关 |

**残留**：运行时诊断（E_CAP_001/E_BUDGET 共 6 例）的
`expected` 仍为空字符串——编译期诊断有 expected、运行时
没有，agent 自修复少一个结构化字段。fix_hint 已非空、
位置与尝试值已齐，所以这是完整性缺口不是可用性缺口；
修法是给运行时诊断填 expected（声明 scope / 预算上限的
结构化描述），成本低，排期见 DESIGN.md M9 节。

### 改需求 diff（同三处需求变更）

| 变更 | M7 mou / py（added+removed） | M9 mou / py | diff 比 | 目标 ≤1.5× |
|---|---|---|---|---|
| 抓取报告 加 Spread 列 | +3/-2 / +2/-2（5/4） | +3/-2 / +2/-2（5/4） | 1.25× | ✓ |
| 日志加 warn_lines | +10/-3 / +4/-0（13/4） | +8/-3 / +4/-0（11/4） | **2.75×** | ✗ |
| API 加 region 列 | +8/-3 / +5/-3（11/8） | +8/-3 / +5/-3（11/8） | 1.38× | ✓ |

日志 diff 从 13 降到 11（标准库重写少了两处），但比值
仍 2.75×：warn 计数要穿过 Stats 结构体（字段定义、解包、
构造、局部、自增、报告行六处），Python 局部变量三处。
这是结构体线程化（字段不可赋值、无 record update 语法）
的成本，标准库修不了；把计数内联进 main 可绕开，但那是
把任务改写成对语言有利的形状，不算改善——如实记未达。

### M7 目标值逐项判定（DESIGN.md M7 节 #1–#9）

| # | 目标 | M9 实测 | 判定 |
|---|---|---|---|
| 1 | 日志 ≤320ms；kernel C 后端 ≤100ms | 47.2ms；22.4ms | ✓（且日志已快于 Python） |
| 2 | kernel asm ≤432ms（不慢于 Python） | 30.9ms（py 424.4） | ✓ |
| 3 | API 10× 完成 ≤500ms/RSS≤128MiB；mouc 编自身 RSS ≤256MiB | 161ms（补充探针中位）/81.9MiB；**378.5MiB** | 半 ✓（自编 RSS ✗） |
| 4 | 三任务行数比 ≤1.8×；改需求 diff ≤py 1.5× | 1.60/1.78/1.78×；1.25/**2.75**/1.38× | 半 ✓（日志 diff ✗） |
| 5 | mouc C 后端编 logstats ≤400ms | 233.3ms | ✓ |
| 6 | mouc 编自身 ≤5.8s | 1.63s（快于 cc 版） | ✓ |
| 7 | 运行时诊断含尝试值+scope+fix_hint | 6 例全含，带 file/line/col | ✓（expected 仍空，见残留） |
| 8 | 任务二进制 ≤64KB；mouc ≤768KB | 最大 59,584B；**985,288B** | 半 ✓（mouc 体积 ✗） |
| 9 | 授权 host 解析到私网被拦 | localhost 被拦，make test 断言 PASS | ✓ |

9 项中 6 项全达、3 项半达（#3/#4/#8 各剩一个子项），
无一项全未达。M7 的七条输项对照：①文本批处理性能 ✓赢回
②聚合规模悬崖 ✓（10× 完成）③纯计算 ✓（快 py 13.7×）
④代码量/diff 半（行数达标、日志 diff 未达）⑤编译速度 ✓
⑥运行时诊断定位 ✓（expected 空为残留）⑦二进制体积半
（任务达标、mouc 未达）。另加 M7 未单列的一项：日志
RSS 33.7MiB 仍高于 Python 12.1MiB（2.8×）。

### 未达成项原因（复测确认）

1. **mouc 自编 RSS 378.5MiB > 256MiB**：编译器是函数式
   结构体拷贝风格（状态显式线程化、每次 emit/visit 分配
   结构体盒与 list 表头盒），arena 永不回收，累计分配
   即 RSS。耗时已快于 cc 版，说明不是算得慢，是分配
   不回收。修法三选一：真 GC / 引用计数、分阶段 arena
   reset（lexer/parser/sema/codegen 中间产物阶段末释放）、
   编译器热点改可变状态。量级都是独立里程碑，不是补丁。
2. **日志 RSS 33.7MiB > Python 12.1MiB**：同根。补充
   探针（同程序改 mem_mb 二分）：累计分配 28–32MiB 才
   跑完，而输入总共 2.65MB——str.split 把每行、每个
   fields 切片都拷贝成新字符串，20 个文件的中间产物
   在 arena 里全部留存到进程结束，RSS≈累计分配。
   Python 逐行迭代+引用计数回收，峰值与文件数无关。
   修法与 #1 同源（回收），或 str 视图/零拷贝 slice、
   流式行迭代器降低累计分配本身。
3. **mouc 体积 985,288B > 768KiB**：text 段 975,394B
   占绝大部分——自举编译器本体 asm 代码膨胀（拆箱后
   仍逐值生成、诊断位置注入约 1581 处、每函数独立
   section 已 gc+strip）。M8 估计诊断描述符化只省约
   35KB，距目标差 199KB，需要代码体积专项（共享
   epilogue/调用序列、常量与描述符表化、运行时按需
   裁剪），不是开关能解决的。对部署的影响有限
   （仍远小于 Python 解释器+标准库），主要是与 C 版
   153KB 的观感差距。
4. **日志改需求 diff 2.75× > 1.5×**：结构体线程化，
   见上。修法是语言层：record update 语法
   （`Stats { ..stats, warn: x }`）或字段可赋值——
   前者加法式、不破坏现有语义，后者动价值语义根基，
   需单独设计评估。
5. **运行时诊断 expected 为空**：运行时诊断构造时未填
   expected 字段（编译期已填）。纯补字段，低成本，
   应在 1.0 前关掉（agent 依赖诊断格式稳定，1.0 后
   改格式成本更高）。

### M9 结论

「替代 agent 日常 Python 胶水」在三类实测任务上现在成立：
抓取写报告快 11–63 倍、日志批处理快 1.24 倍、API 拼装
快 3.8 倍，权限面/诊断时机/预算强制的 M7 胜场全部保持
且运行时诊断补齐定位；代码量代价收窄到 1.6–1.8 倍。
没赢回的是内存回收（长批处理 RSS 随累计分配涨，预算
mem_mb 要按累计量而非峰值量声明，这一点写程序时必须
知道）、编译器自身体积/RSS、结构体改需求涟漪。
后续排期与 1.0 建议见 DESIGN.md M9 节。
验收：`make test` 269 PASS / 0 FAIL（本轮实跑，含
selfhost parity 子集 87/87 与 DNS rebinding 断言）。

## 通用性第 3 轮复测（2026-12-20，--quick 3 轮中位）

场景矩阵与测试矩阵见 SCENARIOS.md 第 3 轮（2.58× → 2.13×）。
bench 任务未改，quick 复测与 M9 结论一致、无回退：fetch
mou(asm) 1.5 ms vs py 80.3（RSS 2.2 vs 19.4 MiB）；logstats
43.9 vs 61.6（RSS 34.1 vs 12.0 MiB，内存不回收仍输）；
api_merge 13.4 vs 52.9；kernel 31.5 vs py 427.4、C 16.2；
startup 1.3 vs 25.3。本轮运行时修复对编译路径的影响：
proc.run poll 空等修复后 mouc build hello 136→30 ms
（as/ld 经 proc 调用，探针实测，见 SCENARIOS.md）。

## 通用性第 6 轮复测：1M 行流式批处理（2026-12-20）

同一任务同数据同输出（200 文件×5000 行=1M 行日志，67MB，
计数 by level/service/hour + 错误签名归一化 + 报告落盘；
输出逐字一致已 diff 校验）。本机 1.5 CPU，3 轮中位
（re.captures 版 1 轮），峰值 RSS 为子进程 ru_maxrss。

| 形态 | 墙钟 | 峰值 RSS | mem_mb |
|---|---|---|---|
| mou 整文件版（第 6 轮前，C 后端） | 17.5s | 2130MiB | 需 >2048 |
| Python 逐行 + re | 2.85s | 13.0MiB | — |
| mou 流式 next_lines+固定列+bump_in_place（asm） | 1.44s | 24.1MiB | 16 通过 |
| mou 流式同上（C 后端） | 0.89s | 12.3MiB | 16 通过 |
| mou 流式 next_lines+逐行 re.captures（asm） | 12.5s | 375MiB | 需 512 |

读法：流式+视图+原地计数把内存从 2130MiB 压到与 Python
同量级（C 后端略低、asm 约 1.9×），固定列解析比 Python
逐行 re 快约 2–3×。仍输项如实记：逐行 re.captures 形态
捕获表逐行分配（约 300B/行累计）+ Pike VM 成本，12.5s/
375MiB 远输 Python——流式治的是文件驻留，治不了逐行
捕获分配；该形态 mem_mb 需按累计量声明。next_line 逐行
装箱约 96B/行（asm），长批处理用 next_lines。

## v1.2.1 复测：PR #1 Tier 1 优化合并后（2026-12-21）

PR #1（NineStars-H，runtime 正则/分配/IO 与 selfhost 编译器
优化）合并后同机复测。1M 行逐行 re.captures 形态用合成
数据（200 文件×5000 行，56MB，stream_log 同逻辑，
3 轮，RSS 为 wait4 ru_maxrss）：

| 形态 | 墙钟 | 峰值 RSS |
|---|---|---|
| mou 流式 next_lines+逐行 re.captures（C 后端） | 2.6s | 308MiB |
| mou 流式同上（asm） | 3.1s | 389MiB |
| Python 逐行 + re（同数据） | 3.1s | 13MiB |

读法：第 6 轮记的 12.5s/375MiB（asm，67MB 数据）已过时——
时间上 captures 形态现与 Python 同量级（C 后端略快），
但内存仍输一个数量级（捕获表逐行分配累计，arena 不
回收），mem_mb 仍需按累计量声明。自编译（asm 后端编
selfhost/main.mou）：1.14–1.21s / 272MiB，此前
1.79s / 432MiB（PR 自述同机口径）；仍高于 256MiB 目标，
差距收窄。验收：make test 382 PASS、make selfhost
551 PASS A/B 逐字节一致、CI 绿。

## v1.3.0：logstats 改 record update + 插值（2026-12-21）

bench/tasks/logstats/task.mou 改为 record update 线程化
（`s = { ..s, total: s.total + 1 }`）+ f-string 报告，
diag.py 的 warn 改需求补丁同步。`sh bench/run_bench.sh
--quick`：三任务 stdout/report 等价断言全过；mod diff
logstats mou +6/-2（此前 +10/-3）对 py +4/-0，2.75×→
2.0×。logstats 40k 行 asm 中位 38.5ms、C 后端 24.2ms、
Python 59.5ms（--quick 3 轮，同机；与历史轮次数据量级
一致，record update 盒拷贝未见可测回归）。

## v1.4.0：保守式 GC（2026-12-22）

验收场景（合成 churn：30 万次逐行 `re.captures` + 插值拼行，
只保留计数，累计分配约 190MiB；3 轮中位，RSS 为 wait4
ru_maxrss，同机）：

| 形态 | 墙钟 | 峰值 RSS | 预算 |
|---|---|---|---|
| C 后端 GC 开 | 0.97s | 41–54MiB | mem_mb 32 通过 |
| asm 后端 GC 开 | 1.09s | 41–55MiB | mem_mb 32 通过 |
| C 后端 GC 关（MOU_GC=off） | 0.96s | 197MiB | 需 mem_mb 512；mem_mb 32 在约 11 万次时 E_BUDGET |

churn 形态回收几乎免费（活集约 100KiB），RSS 降到约四分之一，
剩余峰值是阈值内驻留 + 块粒度 + 保守扫描假阳性（ASLR 相关，
故给区间）。自编译（asm 后端编 selfhost/main.mou，活集大）：
GC 开 2.22s / 221MiB，GC 关 1.26s / 283MiB——RSS 首次低于
256MiB 目标，但时间 +76%：8 次回收、每次全量 mark 活集
（末次活集 143MiB）。这是如实记录的输项：活集占堆大头的
程序回收买内存付时间；增量/分代回收是后续方向，未做。
`tests/m18_gc_churn.mou`（mem_mb 16、20 万次 churn、活结构
穿过回收验完整）双后端 + MOU_GC_THRESHOLD_KB=64 强压通过。

## v1.8.0：分代回收（2026-12-26）

自编译（asm 后端编 selfhost/main.mou，同机 3 轮中位，RSS 为
子进程 ru_maxrss，分进程测）：GC 开 2.35s / 峰值 RSS 约
249MiB，GC 关 1.42s / 359MiB。v1.7 同命令约 2.7–3.0s /
约 318MiB（9 次全量回收，活集涨到约 190MiB）；v1.8 为
22 minor + 4 major。GC 开仍比关慢约 65%（v1.4 时 +76%）：
编译器 young 幸存者大半晋升，minor 仍付根扫描与幸存者
标记，old 垃圾驻留到 major。young 上限放大可再换时间
（钉 64MiB 时约 2.02s / RSS 约 276MiB），默认自适应
max(8MiB, young-live/2, old-live/4) 封顶 64MiB 取平衡。
`tests/m20_gc_generational.mou` 双后端 plain +
MOU_GC_THRESHOLD_KB=64 强压通过；禁用写屏障时崩溃，
证明 remembered set 路径被真压到。
