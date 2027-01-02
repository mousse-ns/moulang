# Agent 语言初稿 v0.1（2026-12-20）

暂名：**Moulang**（待 NineStars 定名）。给 agent 写、给人审的编译型语言；编译器用 C 写。

## 研究结论

截至 2026-12-19，agentlanguages.dev 已收录 74 门面向 agent 的语言，分三派：
语法派（消歧义、一种操作一种写法）、验证派（契约可机械检查）、编排派（约束 agent 协作）。
共识：agent 不需要更聪明的语法，需要**可检查**——写错了编译器能精确指出哪错、为什么错、怎么改。
SafeLisp 等工作证明：效应追踪 + 能力授权 + 资源预算三件套，能把安全边界放进语言本身。

我们的定位：三派各取一点，但以「agent 日常干活」为场景，不做学术玩具：
语法极简消歧义 + 效应/能力进类型 + 结构化诊断。编排不做（那是运行时框架的事）。

## 设计原则

1. **一种操作，一种写法。** 没有语法糖别名，没有隐式转换，没有重载。agent 生成的代码可预测，人审 diff 时不用猜。
2. **无环境权限（no ambient authority）。** 程序启动时什么都碰不了。文件、网络、时钟、随机、进程，全部是显式传入的能力（capability），函数签名里写明它用哪些。
3. **效应进签名。** 函数类型标注效应集：`pure` / `io.read` / `io.write` / `net` / `clock` / `rand` / `proc`。调用方效应必须覆盖被调用方，编译期检查。
4. **错误是值，不是异常。** 一切可失败操作返回 `Result<T, E>`，E 是带稳定错误码的结构体。没有 try/catch，没有 panic 传播（panic 只用于契约违反，立即终止并报结构化诊断）。
5. **契约可写可查。** `require` / `ensure` 写在函数头，编译器能静态证明的静态证，证不了的生成运行时检查。契约失败 = 结构化诊断，不是段错误。
6. **资源预算是一等公民。** 每个程序声明 `budget { cpu_ms, mem_mb, net_bytes }`，运行时强制，超限返回 `E_BUDGET` 而不是被 OOM 杀掉。
7. **诊断为 agent 设计。** 所有编译/运行错误输出 JSON：`{code, span, message, fix_hint}`，错误码稳定不变。agent 拿到就能自修复，不用解析人类散文。
8. **确定性默认。** 同输入同输出；时钟、随机、环境变量都是能力，不给就拿不到。方便复现和测试。

## 语法草案

```
program price_watch {
  budget { cpu_ms: 5000, mem_mb: 64, net_bytes: 1048576 }
  caps { net: net.allow("api.example.com"), out: io.write("report.md") }
}

fn fetch_price(net: Net, sku: Str) -> Result<Int, Err> effects [net] {
  require sku.len > 0
  let resp = net.get("https://api.example.com/price/" + sku)?
  let price = json.int(resp.body, "price_cents")?
  ensure price >= 0
  return ok(price)
}

fn main(caps: Caps) -> Result<Unit, Err> effects [net, io.write] {
  let price = fetch_price(caps.net, "widget-large")?
  caps.out.write("price=" + price.str + "\n")?
  return ok(unit)
}
```

要点：`let` 不可变，`mut` 显式；`?` 传播 Result；字符串拼接只用 `+` 且两边必须同为 Str（数字先 `.str`）；
无类、无继承，结构体 + 函数；无空值，用 `Option<T>`。

## 类型系统（v0 范围）

- 基础：`Int`（i64）、`Float`（f64）、`Bool`、`Str`（UTF-8，不可变）、`Bytes`、`Unit`
- 复合：`List<T>`、`Map<Str, T>`、结构体、`Option<T>`、`Result<T, E>`
- 显式标注为主，局部变量可推断；函数签名必须全标注（agent 写、人审，都受益）
- 无泛型用户定义（v0 只内置容器），无 trait/interface

## 编译器架构（M6 后：selfhost/ 为本体，bootstrap/main.c 存档）

编译器本体是 Moulang 程序：`selfhost/main.mou` import 平铺合并
common（诊断/路径/AST dump/常量折叠）、lexer、parser、sema、
codegen_c、codegen_asm 六个模块。AST 下标式：节点存 `List<Node>`，
子节点用 Int 下标引用；sema 的 ty/uid/aux 回填走 append-only log
物化成平行表（字段不可赋值）。默认 `mouc` 由 bootstrap 编译
selfhost（asm 后端）产出；`make selfhost` 跑完整验收。

## M6 决议与摩擦点

- 新入口（自举证明必要，均一种入口、双后端、SPEC 同步）：
  `sys` 能力/效应（exit/env/cwd/exe_dir/prog——CLI 程序静默退出、
  定位 runtime、usage 文案）；io 目录元数据
  `IoReadDir.realpath/stat`、`IoWriteDir.mkdir`（import 符号链接
  逃逸诊断、读源码三态、建 build/）；`result.is_ok`
  （不传播地分支处理 Result，与 option.or 对称）。
- proc.run 超时 10s→120s：自举编译器调 cc 编译自身生成的 C
  （约 785KB、-O2 约 14s）装不进 10s。curl 仍 10s。
- 默认 mouc 用 asm 后端自举构建：as/ld 构建快，两种构建的
  输出逐字节一致（full 验收含 self-gen-c/asm 三方比对）。
- 摩擦点：无全局变量/字段不可赋值 → 全部阶段状态显式线程化
  （Parser PS、Sema SS、codegen CS/AS、Loader LS），struct 重建
  helper 由脚本生成；作用域 blocks 栈必须真 pop（append-only
  会把父块挤出活跃窗口）；`effects`/`fn` 不能作字段名/变量引用
  （上下文字），改名 effs/fnidx；十进制浮点字面量→binary64
  正确舍入在 Moulang 里用 base-1e9 bignum 实现；诊断的
  candidates/截断/buffer 上限逐处镜像 C 版 snprintf 语义。
- 已知差距（记录备查）：CC/AS/LD 环境变量覆盖在 selfhost 版
  未生效（proc cap 固定 cc/as/ld，任意路径无法用固定 cap 表达；
  bootstrap 版仍支持）；codegen fatal 时 bootstrap 版留下已截断
  的 partial 生成文件，selfhost 版先内存生成后写、不创建文件
  ——诊断一致，文件副作用不同。

## 编译器架构（原 C 版，现 bootstrap/main.c 存档）

```
源码 .mou
  → lexer（手写，单遍）
  → parser（递归下降，LL(1) 友好文法）
  → AST
  → 语义检查（类型、效应、能力、契约收集）
  → 代码生成
  → 链接运行时（libmou_rt.a：字符串、容器、Result、预算计数、能力表）
  → ELF 可执行文件
```

- 代码生成分两步走：v0 先生成 C 代码调 cc 编译（快速验证语言设计），
  v1 改为直接生成 x86-64 汇编（真正的编译型，不依赖 cc）。接口从第一天就按后端可替换设计。
  （M4 已落地双后端，见文末 M4 决议。）
- 编译器本体：C11，单文件起步（目标 < 5000 行），无第三方依赖。
- 运行时：C 写，能力表在启动时由 program 块的 caps 声明构建，越界访问在运行时二次拦截（纵深防御）。

## 里程碑

- M0：lexer + parser + AST 打印，能解析上面的示例
- M1：语义检查（类型/效应/能力）+ JSON 诊断
- M2：生成 C 后端 + 运行时，示例程序真跑通（抓价写文件）
- M3：预算强制 + 契约运行时检查（已完成 2026-12-20，见文末 M3 决议）
- M4：x86-64 汇编后端，摆脱 cc 依赖（已完成 2026-12-20，见文末 M4 决议）
- M5：模块系统 + io 目录作用域 + 标准库补齐 + 真实任务验收（已完成 2026-12-20，见文末 M5 决议）

## 待定

- 名字（Moulang / 其他）——仍待 NineStars 定名，暂名 Moulang 沿用
- 目标平台——**已定（M10）**：v1.0 仅 Linux x86-64，ARM64 C 后端未验证、不承诺可用（见文末 M10 节）
- 标准库范围：JSON、HTTP 客户端是否进 v0——已定进 v0（v0.2 修订 6），
  M7 实测后扩充清单见 M7 节
- 许可证——**已定 MIT**（Copyright (c) 2026 mousse-ns，见 LICENSE）

## v0.2 修订（2026-12-20，依据 RESEARCH.md）

1. **诊断字段扩充**：JSON 诊断除 `{code, line, col, message, fix_hint}` 外，按类别附带
   `expected`（期望类型/构造）、`candidates`（名字解析候选）、`retry`（可否原样重试）。
   理由：Edict 每阶段错误都附修复材料、Codong 的 fix/retry 字段，是 agent 自修复闭环的关键。
2. **效应级预算**：效应可写 `net @limit=10`，调用方按被调用方声明扣费，超限结构化失败；
   程序级 `budget` 保留。理由：AILANG 的 semantic charging 已验证，防 agent 写出无限重试循环。
3. **agent 文档两件套**：仓库根 `AGENTS.md` 只做路由表（写什么先读什么），
   `SPEC_FOR_AI.md` 为整份规范、正反例成对，供注入上下文。理由：Rattle 的 AGENTS.md 路由式写法 + Codong/Intent 的规范注入。
4. **契约迁签名区（M1）**：`requires/ensures` 移到返回类型之后、函数体之前；M0 先解析体内写法兼容示例。
   理由：Rattle 契约在签名区，人审一眼看到承诺；Intent 证明契约必须是语法的一部分，可选的会被 agent 跳过——
   故 M1 起 lint 对无契约的效应函数警告（不强制，胶水脚本摩擦优先）。
5. **顶层平铺明文化**：无嵌套定义、无类，函数与结构体只在顶层；文法保持 LL(1) 友好、递归下降无回溯。
   理由：MoonBit 平铺生成近乎线性；Axis 的 LL(1) 约束降低生成与解析双侧歧义（前缀表达式不学，牺牲人读性）。
6. **标准库决议**：JSON 与 HTTP 客户端进 v0；一种操作一个入口、零外部依赖、无包管理器。
   理由：Codong 九模块零依赖验证了胶水场景的可行性；我们的差异在效应/能力层，Codong 那里是空的。

## 自举路线（2026-12-20，NineStars 定目标）

定位不变：给 agent 干活、能力/效应/Result/预算/JSON 诊断。自举是验收手段，不是新定位——
语言能不能写出它自己的编译器，写不出说明表达力有洞。

### 定义与验收标准

1. C 版编译器（bootstrap）编译 Moulang 版编译器源码 → 二进制 A；
2. A 编译同一份源码 → 二进制 B；
3. A 与 B 行为一致：对全部测试用例（合法/非法/示例）输出相同的诊断、AST 与生成代码
   （逐字节比对生成代码与诊断 JSON；二进制本身不要求逐字节相同）；
4. 达成后 C 版退役为 bootstrap 存档（只保留能编出 A 的最小版本，不再加功能）。

### 为自举必须补的能力与排期

| 能力 | 为什么自举需要 | 排期 |
|---|---|---|
| 文件读写能力（io.read/io.write） | 读源码、写生成代码 | M2 已有（单文件作用域；M6 前扩到目录作用域或多文件清单） |
| 字符串驻留与哈希表进标准库 | 符号表、关键字表 | M2 运行时有 Map<Str,T>；驻留 API 在 M5 前补（一种入口：`str.intern`） |
| 命令行参数能力 | 编译器要收 argv（build/-o/文件） | M3 与预算一起设计（`args` 能力，效应 `proc` 或独立 `args`，届时定） |
| 进程调用能力（proc.allow） | 调汇编器/链接器/cc | M3/M4：`proc.run` 返回 Result，作用域是命令名白名单 |
| 模块系统（多文件） | 编译器源码拆分，单文件不可维护 | M5 设计、M6 前落地；顶层平铺不变，模块只是文件分组与命名空间 |
| 足够大的堆与递归深度 | 编译器 AST/符号表规模 | M3 预算强制时给编译器程序留足 mem_mb；递归深度运行时计数并结构化报错，不段错误 |
| 确定性输出 | A/B 比对的前提 | 全程：生成代码不含时间戳/随机/地址；Map 迭代若引入必须排序输出 |
| 更大标准库（排序、字符串查找/切片、整数解析） | lexer/parser/代码生成日常所需 | 按需加入，每加一个入口要在真实任务或自举代码里证明必要 |

### 里程碑重排与验收

- **M2 生成 C 后端 + 运行时**：`mouc build file.mou -o prog` 生成 C 调 cc 出 ELF；
  示例真跑通（本地 HTTP 抓价写报告、文件写读打印）；能力作用域运行时拦截；
  旧测试不回归。验收：`make test` 全绿含 build 运行测试。
- **M3 预算强制 + 契约运行时检查**（已完成 2026-12-20）：cpu/mem/net 超限结构化
  E_BUDGET 而非被杀；`@limit` 效应扣费强制；requires/ensures/require/ensure
  生成运行时检查，违反报 JSON 诊断；命令行参数与 proc.run 能力落地；
  递归深度保护。验收：`make test` 115/115，含超限/违约程序的错误码与退出码断言。
- **M4 x86-64 汇编后端**（已完成 2026-12-20）：直出汇编、调 as/ld，摆脱 cc 依赖；
  生成 C 后端保留为对照。验收：同一批示例两后端行为一致，汇编版不依赖 cc 构建。
  实测 `make test` 136/136，含双后端 parity（hello/price_watch_local/coverage/
  m3 全套：args/proc/契约违约/预算超限/递归）、确定性断言与无 cc 构建断言。
- **M5 模块 + 标准库 + 真实任务验收**（已完成 2026-12-20）：模块系统落地（不只是设计）、
  io 目录作用域、标准库补齐自举必需项；一个抓取+报告场景程序用 Moulang 写成并双后端实跑。
  验收见文末 M5 决议。原「实际跑一周」未做，无现流程产出可比对，
  以 live 抓取 + 快照离线验收代替。
- **M6 自举**（已完成 2026-12-20）：编译器用 Moulang 重写（selfhost/，
  lexer/parser/sema/双后端 codegen 按模块拆分），按上文 A/B 标准验收通过
  （`make selfhost`：A 编 B，A/B 对全部用例诊断/AST/生成代码逐字节一致）；
  C 版退役为 bootstrap/ 存档。决议与摩擦点见下 M6 节。

### 取舍原则：为自举不牺牲便利

- 新语法/新标准库入口只在自举代码或日常任务**证明必要**时加入，不预先铺功能面
  （AILANG 铺太大的教训，见 RESEARCH.md）。
- 「一种操作一种写法」、无隐式转换、效应进签名不变；自举代码也必须遵守，
  写不顺先怀疑语言设计、记录摩擦，不开后门语法。
- 编译器自身是最大的真实程序：它需要的便利（字符串处理、容器、诊断）就是 agent 日常需要的，
  两边共用一套标准库，不为编译器做专用扩展。

## M3 语义决议（2026-12-20）

1. **预算超限分两条路径、同一错误码 `E_BUDGET`**：net_bytes 与 `@limit`
   在 Result 路径上返回 Err（传播到 main 退出 1）；cpu/mem 在纯计算路径
   无 Result 可传播，结构化 panic 退出 3。未声明的 budget 字段无上限，
   显式 0 是零额度。cpu 计本进程 CPU 时间，检查点在函数入口与每轮
   while 循环；mem 计运行时堆分配累计字节，分配前检查；net_bytes 计
   响应 body 累计，超限整次失败、body 不截断。子进程 CPU/内存不计入
   budget，由 10 秒超时与 16 MiB 输出上限约束。
2. **`@limit=N` 是每次激活的额度**，不是全程序累计：该函数一次调用期间
   该效应的原始操作（含被调函数内的）至多 N 次，嵌套激活各自计数同时
   扣费，尝试即计数。理由：防无限重试要的是单次任务的额度；全程序累计
   会让长驻/多次调用的合法程序在不可预测的时点死掉。
3. **契约**：requires 入口查、体内 require/ensure 立即查、含 `result`
   的体内 ensure 捕获变量值延迟到 epilogue 查、签名 ensures 在 epilogue
   查；`?` 传播路径也过 epilogue。违反 `E_CONTRACT_001` 单行 JSON
   （function/contract/line/col）退出 3。契约表达式必须纯（E_SEMA_014）。
4. **args 独立效应**（不并入 proc）：读 argv 与起进程是两种权限。
   `caps { args: args.system() }`，唯一入口 `args.list() -> List<Str>`，
   不含程序名。
5. **proc.run(argv)**：命令即能力作用域，不经 shell fork/execvp；作用域
   只接受裸名（PATH 解析）或绝对路径，相对路径/shell 语法运行时
   E_CAP_001。非零退出码是 Ok(ProcResult) 的数据不是 Err；exec 失败/
   信号/超时/输出超限是 Err E_PROC_001。
6. **递归深度上限 8192** 层激活，超限 E_STACK_001 退出 3。

## M4 决议（2026-12-20）

1. **后端选择**：`mouc build --backend=c|asm`（`--asm` 简写），默认仍为 C。
   理由：C 后端先落地、是行为对照基准（oracle），asm 后端新落地先以
   parity 测试证明；默认切换等 M6 自举时再定。自举不受影响：Moulang
   版编译器用 proc.run 调 as/ld，构建自身走 asm 后端即可，不依赖默认。
2. **运行时取舍**：目标是「生成代码不依赖 cc」。运行时 `mou_rt.c` 由
   `make runtime` 用 cc 预编译一次为 `runtime/mou_rt.o`（bootstrap
   存档，与自举后 C 版编译器的定位相同）；`mouc build --backend=asm`
   本身只调系统 as/ld，对象缺失报 E_BUILD_001 提示 `make runtime`，
   绝不偷偷调 cc 现编。链接依赖系统 crt1.o/crti.o/crtn.o、libc 与
   动态链接器，mouc 在标准库目录直接查找（不向 cc 查询路径）。
   把运行时重写为汇编/Moulang 不在 M4 范围——A/B 自举验收只要求
   编译器行为一致，运行时作为 bootstrap 存档长期共用。
3. **值表示与 ABI**：asm 后端所有值统一为运行时装箱模型 MouVal
   （128 字节栈槽），生成函数用指针 ABI
   `void mou_fn_<name>(MouVal *out, MouVal *arg0, ...)`（SysV AMD64，
   out+前 5 参走寄存器、其余走栈，调用点 rsp 16 字节对齐）。
   Int/Float/Bool 算术比较、短路、控制流直接汇编（Float 走 xmm）；
   容器/Option/Result/能力/json 等复杂操作调运行时 `mou_asm_*`
   指针 ABI 辅助函数。结构体是字段 MouVal 槽数组的堆装箱；
   List/Map/Option/Result/Caps/ProcResult 与 C 后端同一套堆装箱。
   覆盖全部语言特性（类型/结构体/List/Map/Option/Result/?/契约含
   延迟 ensure/budget/@limit/能力/args/proc/递归深度），无子集。
   指针 ABI 也方便 M6 自举代码生成器直接产出同样的汇编。
4. **确定性**：生成汇编无时间戳/路径/地址，常量按首次使用序驻留、
   标签顺序编号；同一源码两次生成逐字节一致（测试含不同路径拼写）。
   这是自举 A/B 逐字节比对生成代码的前提。
5. **parity 顺手修的 C 后端/运行时洞**（asm 对照暴露）：
   ① Err/Response/能力值的 `==` 在 C 后端生成非法 C（结构体 ==），
   改走 mou_val_eq；② 未知类型上的方法调用 C 后端不求值 base/实参
   （跳过索引 panic），改先求值；③ MouVal/MouOption/MouResult 的
   tag/has/ok 改 int64 消 padding——此前装箱副本 byte-compare 相等
   被 padding 垃圾字节污染（`ok(5) == ok(5)` 在 C 后端为 false）。
6. **已知差异**（写进 SPEC）：mem 预算计量因装箱分配不同、卡边界
   程序超限时点可差（cpu/net/@limit 一致）；实参求值顺序 asm 为
   左到右、C 后端由 cc 决定未规定；asm 栈帧每值 128 字节，局部多
   的函数深递归可能先耗尽系统栈而非触 8192 深度上限。
7. **自举还缺什么**（M5/M6）：模块系统（多文件）；标准库补齐
   （排序、字符串查找/切片、整数解析、str.intern 驻留）；io 能力
   扩到目录作用域或多文件清单（编译器要读多文件源码、写生成代码）；
   然后用 Moulang 重写编译器本体。已就绪的自举前置：args/proc 能力
   （调 as/ld）、确定性汇编输出、asm 后端全语言覆盖、递归深度保护。

## M5 决议（2026-12-20）

### 模块系统：平铺合并，不做命名空间

`import "lexer.mou"` 写在文件顶部（其它声明之前，一种写法）。所有文件的
fn/struct 合并进一个平铺命名空间，调用不带限定名。取舍：命名空间
（`lib.point_sum`）要给每个名字加模块身份，符号表、候选名、诊断、代码生成
全要跟着改，而自举编译器恰恰想要一张平铺符号表；平铺的代价是全程序
名字唯一，靠重名诊断兜底（E_SEMA_008，`file` 字段指第二处定义，
message 带第一处 `file:line`）。program/budget/caps 只在主文件
（导入文件里出现 E_IMPORT_004）——能力授权面只在一个文件里审计，
这正是能力模型要的。加载为深度优先前序（自身声明在前、import 按
书写序在后）、按 realpath 去重（菱形只合并一次）、循环 E_IMPORT_002
带完整链、缺失 E_IMPORT_001。路径相对导入文件解析，必须留在主文件
目录树内：词法 `../` 逃逸与符号链接逃逸（realpath 复查）都报
E_IMPORT_003；树内 `../` 合法。诊断 JSON 统一加 `file` 字段
（编译器/语义/契约 panic 都有；无源位置的运行时诊断为 `""`），
单文件程序的 file 就是规范化后的主文件路径——路径拼写规范化
（去 `./`）保证 asm 生成确定性不被调用拼写污染。

### io 目录作用域

`io.read_dir("src")` / `io.write_dir("build")` 新能力构造器（类型
IoReadDir/IoWriteDir，效应仍是 io.read/io.write），方法
`read(rel)` / `write(rel, text)`。一种入口，不做清单式多路径：
目录就是作用域声明，审计面仍是一行。运行时逐次复查相对路径
（绝对/空/NUL/`..` 逃逸 → E_CAP_001 不开文件），目标或父目录存在时
再做 realpath 包含检查堵符号链接。旧单文件 io.read/io.write 不变。
没有列目录能力：编译器要读哪些文件由 import 图决定，不需要枚举；
真需要时再按「证明必要」加。

### 标准库补齐（每项一种入口，模块形式）

与 json/map 同形：`str.find(hay, needle, start)`（start 参数让重复扫描
不必切片再找）、`str.slice`（clamp、永不 panic）、`str.byte_at`
（lexer 按字节遍历；不做 chars 迭代器）、`str.intern`（驻留，
值语义不变）、`str.to_int`（严格解析，Err E_STR_001 不回绕）、
`list.push` / `map.put`（返回新表头、必须赋值回去；底层容量复用
摊销 O(1)，旧表头看不到追加/更新——编译器建 token/AST 表的性能
前提，纯拷贝版是 O(n²)）、`list.sort`（仅 Int/Str，稳定，新表）、
`map.keys`（升序，唯一确定性迭代序）。
写抓取报告程序与对照自举需求时另发现三个洞，一并补：
`err.make(code, message)` + `Err.code/.message`（此前用户根本造不出
Err 值，编译器报诊断无路）、`option.or(opt, fallback)`（此前
map.get/list.get 的值取不出来，Option 只能比相等）、
容器深相等（此前 `[1,2]==[1,2]` 两后端都为 false——表头指针字节
比较；现 MouVal 给 List/Map/Option/Result/Struct/Caps/ProcResult
分标签递归深比，Map 与插入序无关；C 后端结构体装箱改 MouVal
字段槽数组与 asm 同形，否则结构体进容器后两后端相等语义分叉）。
没加的：str.split/trim/contains（find+slice 循环够用）、
str.to_float（价格用整数分，Float %g 格式化会漂移）、
list 排序比较器（抽键排序）、列目录。摩擦记录见下。

### 抓取+报告场景验收

M5 用一个多文件程序验收「抓取价格表 → 解析 → 写报告」场景：
net 能力只许声明的单个域名，价格全程整数分，报告经 io.write_dir
写出并打印；`offline` 参数改读本地快照供离线验收进 make test。
当时绑定的具体网站与商品是特解，已于 2026-12-20 移出仓库；
场景化通解见 examples/fetch_report.mou（合成 fixture，双后端
stdout 与报告逐字节一致，tests/run_m5.sh 覆盖）。

### 摩擦点（写抓取报告程序 + 对照自举时记录）

1. 无 split/trim：解析 HTML 单元格靠 find 标记 + slice，够用但啰嗦；
   标记字符串在每行重复。编译器 lexer 同理靠 byte_at 循环。
2. 无 match/if-let：Option/Result 分支靠 option.or / `?` / 相等比较；
   想「看一眼 Err 再决定」只能比相等或传播，收集多条语义错误时
   编译器得自己写 JSON 再 err.make 收尾（可行，已有路）。
3. 字段不可赋值 + 容器更新靠表头线程化：AST 节点若是
   `struct Node { kids: List<Node> }`，kids 不能原地追加；
   M6 编译器应采用下标式 AST（节点表 + Int 下标/区间），
   或每次重建节点。这一条是 M6 设计约束，不是临时别扭。
4. Float 格式化只有 %g：价格/金额必须整数分（已照做）；
   生成代码里写浮点字面量同理要小心。
5. `str.find` 三参数每次都要写 start：啰嗦但一种写法，
   换来重复扫描不拷贝大串。保留。
6. 顺手修的存量 bug：asm 浮点常量只 align 8，`xorpd`（浮点取负）
   要求 16 字节对齐，rodata 布局奇偶变化时段错误——M5 新增
   契约 file 字符串改变布局后 coverage 当场崩，改 align 16。
   教训：对齐类 bug 靠 parity 全量跑才暴露，单测小程序测不出。

### 遗留与 M6 准备度

已就绪：多文件模块（编译器可拆 lexer/parser/sema/codegen）、
io 目录作用域（读多源码/写生成代码）、args/proc（调 as/ld）、
字符串/容器标准库（find/slice/byte_at/intern/to_int/push/put/
sort/keys）、err.make + 诊断 file 字段、确定性生成（多文件 asm
两次逐字节一致已测）、深相等（A/B 比对 AST/诊断可用）。
M6 开工前要定的设计（不阻塞开工）：下标式 AST 表示（摩擦 3）、
符号表用 Map<Str, Int> 下标还是 List 线性查（intern 后可比指针
语义未暴露，仍按内容比，Map 够用）、诊断收集的写法（摩擦 2）。
明确不做（等证明必要）：命名空间模块、列目录、split/trim、
to_float、match。C 版编译器退役标准不变（DESIGN 自举路线节）。
验收：`make test` 169/169（M4 基线 136 + M5 新增 33），含模块五类
诊断、io 目录越界拦截（词法 + 符号链接）、标准库每项、抓取报告离线
双后端一致、多文件 asm 确定性、ASan/UBSan 与 -Wall -Wextra 无警告。

## 安全边界补充（2026-12-20 外部审查）

- `net.get` 只允许 http/https 协议（运行时校验 + curl `--proto` 双重限制），
  authority 含 `@`（userinfo）显式拒绝；curl 参数以 `--` 分隔防选项注入，`-q` 禁用户配置。
- 私网/回环：scope 是显式声明的单一 host，声明 `127.0.0.1` 即有意允许本地服务
  （本地测试依赖此行为）；未声明的私网 host 一律拦截。
- DNS rebinding 边界：scope 按 host 名校验，解析结果不复查——恶意 DNS 把已授权
  host 解析到私网地址时运行时不拦截。此为已知边界，后续可用 curl `--resolve`
  固定解析或解析后校验 IP 段收紧，排入 M8 改善候选。
- 许可证已定：MIT（Copyright (c) 2026 mousse-ns），见 LICENSE。

## M7 实战对比 + 赛马 + 后续计划（2026-12-20）

M7 做了什么：三个 agent 日常场景任务（抓取报告 / 日志批处理 /
API 数据拼装）Moulang 与 Python 同输入同输出各写一遍
（bench/tasks/），同机 7 轮赛马（bench/run_bench.sh，离线可复现），
同类错误注入对比诊断。完整数据与原文见 BENCH.md。要点：权限面/
诊断时机/启动与小任务 Moulang 赢（未授权路径 Python 静默读出
SECRET、Moulang 事前拦截；抓取报告端到端快 4.3 倍）；文本批处理慢
Python 68 倍、聚合 10 倍规模撞 512MiB 内存预算失败、代码量约
2.5 倍、编译器编自身 10.9 秒且峰值 RSS 1.34GiB。定位「替代
Python 胶水」目前只对小抓取类任务成立，批处理/聚合要等 M8。

### 里程碑表（M7–M9）

| 里程碑 | 内容 | 验收 |
|---|---|---|
| M7（本轮，已完成） | 三任务实战对比 + 赛马实测 + 诊断注入 + 改需求 diff；结论 BENCH.md；后续计划本节 | bench 一键离线重跑；make test 全绿不回归 |
| M8 改善 | 逐项修 M7 输项（下表，每项对应 M7 数据与目标值）；标准库扩充；运行时诊断补齐 | 每项达到目标值或如实记录未达；make test + make selfhost 全绿；新标准库入口在 bench 任务重写中证明必要 |
| M9 复测 | 同任务、同输入、同 bench 脚本原样重跑（任务代码只许用 M8 新标准库重写，且保留旧版对照行数）；与 M7 数据逐项对照出 BENCH 更新 | M7 输项逐项给出改善倍数；未达目标的项明确写未达，不换口径 |

### M8 改善清单（逐项对应 M7 数据）

| # | M7 输项（数据） | 根因 | M8 改善 | 目标值（M9 同脚本复测） |
|---|---|---|---|---|
| 1 | 日志任务 4341.5ms，慢 Python 68 倍；去 cpu 预算后 100ms | `mou_str_find` 逐字节 + while 每轮调 `clock_gettime(CLOCK_PROCESS_CPUTIME_ID)`（~0.85µs/次） | 预算检查摊销：检查点计数器每 1024 次才读时钟（str.find 每 4096 字节、sort 每 1024 合并步同理）；超限检出延迟有界（≤1024 次操作）并写进 SPEC | 日志任务 ≤320ms（≤5× Python 的 64.3ms）；kernel C 后端 ≤100ms |
| 2 | kernel asm 2354.5ms 慢 Python 5.4 倍；去预算仍 573ms > Python 432ms | asm 后端 128 字节 MouVal 装箱拷贝、无寄存器分配 | asm 后端 Int/Float/Bool 局部变量与中间值拆箱（8 字节槽/寄存器），算术不经 MouVal 拷贝；复杂值保持装箱 ABI | kernel asm（带预算）≤432ms（不慢于 Python） |
| 3 | API 聚合 10 倍规模撞 512MiB E_BUDGET 失败；本规模 RSS 68MiB（Python 12.3MiB）；mouc 编自身 RSS 1.34GiB | Map 线性数组 get O(n)、put 更新整表拷贝（144B/项）、arena 永不回收 | Map 改哈希表（开放寻址，get/put 摊销 O(1)）；put 更新不再整表拷贝（旧表头语义用写时拷贝+引用计数保）；分配器改块式 arena + 大块复用，calloc 改 bump 分配 | API 10 倍规模（2000u/30k 订单）完成且 ≤500ms、RSS ≤128MiB；mouc 编自身 RSS ≤256MiB |
| 4 | 代码量 1.9–2.6 倍于 Python；改需求 diff 更大（日志 +10/-3 vs +4/-0） | 标准库缺件（下节清单）+ 结构体加字段涟漪 | 标准库扩充（下节）；bench 三任务用新入口重写并记录行数变化 | 三任务行数比均 ≤1.8 倍；改需求 diff 不大于 Python 的 1.5 倍 |
| 5 | C 后端编中等程序 1543.4ms（cc 等价 C 的 13.4 倍） | 每次 build 从源码重编 runtime/mou_rt.c | C 后端改链预编译 runtime/mou_rt.o（与 asm 后端同物），缺失时 E_BUILD_001 提示 make runtime | mouc C 后端编 logstats ≤400ms |
| 6 | mouc 编自身 10941.1ms（cc 编等价 C 版 2889.0ms 的 3.8 倍） | 编译器本体吃 #1/#3 的亏（逐字节 find 检查 + Map 拷贝 + arena） | #1+#3 落地后复测；仍慢则 profile 编译器热点（lexer/sema）再定 | mouc 编自身 ≤5.8 秒（≤2× cc 版） |
| 7 | 运行时诊断 file/line 空、fix_hint 空；host 消息引 scope 不引尝试值 | 运行时诊断无源位置通道、消息模板简陋 | 能力调用点位置进运行时（生成代码传 file/line）；E_CAP_001 消息含尝试的 host/路径与声明 scope；E_CAP/E_BUDGET/E_IO/E_NET 补 fix_hint；错误码表逐码补「agent 怎么修」 | 注入用例运行时诊断含尝试值+scope+fix_hint（diag 脚本断言） |
| 8 | 任务二进制 86–94KB，约等价 C 的 5 倍；mouc 1.0MB vs C 版 149KB | 运行时全量静态链入、未 strip、asm 代码膨胀 | 链接加 --gc-sections + strip（或 mouc --strip 选项）；运行时按功能分段 | 任务二进制 ≤64KB；mouc ≤768KB |
| 9 | DNS rebinding 已知边界（安全边界补充节） | host 名校验后解析结果不复查 | curl --resolve 固定解析或解析后校验 IP 段（私网拦截，未声明时） | 注入用例：授权 host 解析到私网被拦（本地 hosts 模拟） |

不做/缓做（M7 数据不支持现在做）：编排/多 agent、泛型用户定义、
trait、包管理（见下）、GC 全量回收（先块式 arena + Map 修复，
M9 数据再决定是否需要真 GC）。

### 标准库扩充清单（M8，每项一种入口、bench 任务证明必要）

按 M7 摩擦排序：`str.split(s, sep)`、`str.trim`、`str.contains` /
`str.starts_with`（日志任务逐行手切）；`io.list_dir` 能力
（目录作用域内列名，日志任务免构造文件名；效应 io.read，
作用域规则同 read_dir）；JSON 树解析 `json.parse(body)` →
`Json` 值 + `json.get/keys/len`（API 任务吃真实嵌套载荷，
现有 json.int/str 等扁平入口保留）；`list.sort_by(xs, keys)`
或键值对排序入口（Top N 免选择循环）；`str.to_float` +
定点格式化 `float.format_fixed(x, digits)`（价格类免整数分
绕法，但整数分仍推荐）；`int.to_float` / `float.to_int`
（显式转换，M6 边界）；`str.join(list, sep)`（报告拼装免
逐段 concat）；Map 支持 Int 键或 `map` 键类型放宽评估
（id.str 来回转）——先评估语义代价，不预先承诺。
match/if-let 继续不做：option.or + result.is_ok 在三任务中
够用，M8 重写后再评估。

### 包管理：M8 不做，给理由

建议：**不做包管理器、不做注册中心**，M8 只做「同目录 import +
手动 vendoring」文档化。理由：① 当前定位零依赖、能力面一处
审计，包管理引入传递依赖后 caps 审计面被依赖树稀释，与核心
卖点冲突；② 模块系统是平铺合并、无命名空间/版本概念，
包管理需要先解决命名冲突与版本解析，那是独立里程碑的量；
③ M7 数据显示当前瓶颈是性能与标准库，不是代码复用（抓取报告任务
复制解析代码的痛是真的，但量级小于 68 倍性能差）。触发重估的
条件：出现第二个真实项目需要共享同一库、或标准库扩充后仍有
高频重复代码。届时先做 vendoring + 内容哈希锁定（无注册中心），
再谈发布。

### ARM64

asm 后端仅 x86-64（MouVal 指针 ABI、SysV 约定）。原路线：M8 先让
C 后端在 ARM64 上可 build+test（运行时是可移植 C，生成 C 无
x86 假设；CI 加 qemu-aarch64 或 ARM runner 跑 make test 子集），
作为 ARM64 的可用路径；asm 后端 ARM64 版（AAPCS64、拆箱后
寄存器分配一并设计）排 M9 之后，按真实需求触发。
**M10 决议（取代上句的 SPEC 措辞计划）**：该路线未实施、无
ARM64 实测条件，v1.0 明写「仅 Linux x86-64，ARM64 C 后端
未验证」，不宣称 ARM64 可用；将来真做时以 qemu-aarch64 或
ARM runner 跑通 hello + 测试子集为验收，再改 SPEC/README。

### 文档与示例

SPEC_FOR_AI 升 v0.8（M8 新入口 + 预算检查摊销语义 + 运行时
诊断新字段）；bench 三任务作为官方示例进 examples/ 或文档
引用（真实任务比玩具示例更能校准 agent）；错误码表逐码补
修复动作；README 状态行随里程碑更新；AGENTS.md 路由表加
bench/BENCH.md 一行。许可证已定 **MIT**（LICENSE 在仓，
Copyright (c) 2026 mousse-ns），发布产物与文档统一标注。

### 版本号与发布节奏建议

语义化版本 0.x 阶段：M7 对应 **v0.8.0**（SPEC 现 v0.7/M6），
M8 → v0.9.0，M9 复测达标后评估 v1.0.0（达标标准：上表目标值
全达或仅剩明确记录的未达项且不阻塞日常胶水替代）。节奏按
里程碑发版不按日历：每版附 mouc + runtime/mou_rt.o 预编译产物
+ 校验和 + BENCH 数据快照 + changelog（错误码/诊断格式变更
必须在 changelog 明示，agent 依赖稳定码）。1.0 前不承诺
语言兼容性，但错误码只增不改义。

## M8 改善实施（2026-12-20，bench --quick 3 轮中位 + 探针）

逐项对照 M7 节目标值。bench 三任务已用新标准库重写（功能等价、
同输入同输出，bench 等价断言全过），M7 原始数据保留在 BENCH.md，
M8 数据附在 BENCH.md M8 节，M9 同脚本复测。

1. **预算检查摊销**：cpu 检查点每 1024 次读一次时钟（首次必查，
   `cpu_ms: 0` 仍立即失败）；str.find 改 memchr 跳字节、每 4096
   候选位置一检查点。语义：超限检出延迟 ≤1023 个检查点，仍
   E_BUDGET。日志任务 4341.5ms → **48.2ms**（Python 63.8ms，
   目标 ≤320ms **达成**，且已快于 Python）；kernel C 后端
   1710.3 → **22.3ms**（目标 ≤100ms 达成）。
2. **asm 拆箱**：MouVal 128B → 40B（tag+union），复杂值 48B 栈槽，
   Int/Float/Bool 局部/参数 8B 拆箱槽，结构体字段紧凑布局 +
   rodata 描述符深相等，标量窄 store，整数除法内联 idiv。
   kernel asm 2354.5 → **30.8ms**（Python 420.4ms，目标 ≤432ms
   **达成**，约 13.6 倍快于 Python，接近 C 的 16.2ms）。
3. **Map/分配**：Map 改持久化 treap（键哈希优先级，put 路径拷贝
   O(log n)、不整表拷贝；不用开放寻址哈希表是因为表头被生成
   代码大量按值拷贝，引用计数不可靠，treap 保持旧表头不可见
   更新的价值语义；keys 中序升序、深相等不变）。块式 arena
   （4MiB bump）+ 内部 scratch free list（带容量头防溢出）。
   API 10×（2000 users/30000 orders）：M7 撞 512MiB 预算失败 →
   **完成，143–234ms、RSS 83.9MiB**（目标 ≤500ms/≤128MiB 达成；
   Python 134ms）。mouc 编自身 RSS 1338.9 → **387.6MiB**
   （目标 ≤256MiB **未达成**：编译器函数式结构体拷贝风格下每次
   emit/visit 分配结构体盒与 list 表头盒、arena 永不回收；
   下一步需 GC 或编译器改可变状态，超出 M8 范围）。
4. **标准库**（清单内，双后端+测试+SPEC）：str.split/trim/
   contains/join/to_float、int.to_float、float.to_int/
   format_fixed、list.sort_by（稳定、长度不一致 panic）、
   io.list_dir（IoReadDir 方法，作用域复查+排序）、JSON 树
   （json.parse/get/keys/len + as_int/as_str/as_float/as_bool
   提取器——树值取标量所必需，属 JSON 树解析一部分；未加
   starts_with，清单外）。bench 行数比：抓取报告 162/101=1.60×、
   日志 98/55=1.78×、API 123/69=1.78×（目标均 ≤1.8× **达成**；
   M7 为 1.88/2.58/2.46×）。改需求 diff（added+removed）：
   抓取报告 5 vs 4（1.25×）、API 11 vs 8（1.38×）达成 ≤1.5×；
   日志 11 vs 4（2.75×）**未达成**——warn 计数须穿过 Stats
   结构体（字段+初始化+返回+局部+自增+报告六处），Python
   局部变量三处；这是结构体线程化成本，标准库修不了。
5. **C 后端链预编译 runtime.o**：不再重编 mou_rt.c；缺失报
   E_BUILD_001 提示 make runtime；发布须带 mou_rt.h+mou_rt.o。
   mouc C 后端编 logstats 1543.4 → **237.5ms**（目标 ≤400ms 达成）。
6. **自举编译耗时**：mouc 编自身 10941.1 → **约 1.47–1.64s**
   （目标 ≤5.8s **达成**；cc 编 bootstrap 2967.9ms，已快于 cc 版）。
7. **运行时诊断**：生成代码在能力/模块调用、while、函数入口、
   索引、整数除法处记录 file/line/col；message 带尝试值+scope
   （host/URL、路径、命令）；fix_hint 按码非空。diag 注入实测：
   三任务 unauthorized 均带位置+尝试值+scope+fix_hint（目标达成）。
   剩余：运行时诊断 `expected` 仍为空字符串；用户自造 Err 无位置。
8. **二进制瘦身**：两后端 gc-sections+strip、每函数独立 section。
   任务二进制抓取报告 59,584 / 日志 47,168 / API 59,448 / kernel
   26,600 字节（目标 ≤64KB **达成**；M7 为 78–94KB）。
   mouc 1,025,800 → **985,288 字节**（目标 ≤768KB **未达成**：
   text 约 961KB，诊断位置注入约 1581 处，描述符化估计只省
   约 35KB；需代码体积专项，超出 M8 范围）。
9. **DNS rebinding**：hostname scope 先解析、任一地址私网/回环/
   link-local/CGNAT/保留/多播/文档段（含 IPv4-mapped）即
   E_CAP_001（带 host+解析 IP），校验后 curl `--resolve` 固定
   第一个已校验地址 + `--noproxy "*"`、不跟随重定向；IP 字面量
   scope（含私网/回环）显式声明允许直连。实测 localhost 被拦、
   127.0.0.1 本地测试通过（目标达成）。剩余边界：只固定第一个
   已校验地址、无多地址回退；TLS 按 hostname 校验证书/SNI。

其它实测：抓取报告离线 1.4ms（py 84.3）、本地抓取 10.9ms（py 123.6）；
API 常规 18.6ms/RSS 9.3MiB（py 55.9ms/12.6MiB）；日志 RSS
44.2 → 34.5MiB（py 12.2，仍偏高：split 逐行分配字符串）。
验收：make test 全绿（见汇报 PASS 数）、make selfhost 完整 A/B
405 passed / 0 failed、-Wall -Wextra -Werror 无警告、ASan/UBSan
在 make test 内通过。未达成三项：mouc 自编 RSS 387.6MiB（>256）、
mouc 体积 985KB（>768KB）、日志改需求 diff 2.75×（>1.5×），
原因如上，留 M9 评估（GC/可变状态、代码体积、结构体线程化）。

## M9 复测结论与 1.0 评估（2026-12-20，全量 7 轮中位）

同任务、同输入、同 bench 脚本原样重跑（`sh bench/run_bench.sh`
非 --quick，同机同口径，脚本与任务代码均未改），完整数据与
逐项判定见 BENCH.md M9 节。要点：M7 目标 9 项中 6 项全达、
3 项半达（#3 mouc 自编 RSS、#4 日志改需求 diff、#8 mouc
体积各剩一子项），无全未达。日志任务 4341.5→47.2ms
（M7 慢 Python 68 倍 → 快 1.24 倍）、kernel asm
2354.5→30.9ms（快 Python 13.7 倍）、API 10× 从撞预算失败
到 161ms/81.9MiB 完成、自举编译 10.94→1.63s 且快于 cc 编
等价 C 版、运行时诊断补齐位置/尝试值/fix_hint、DNS
rebinding 已拦。`make test` 269 PASS / 0 FAIL。

### 是否进 1.0：建议「M10 收尾后进」，不直接打 1.0

M7 节定的达标标准是「目标全达或仅剩明确记录的未达项且
不阻塞日常胶水替代」。按此标准 M9 已满足后半句：三类
实测任务（抓取报告/日志批处理/API 拼装）全部快于 Python，
未达三项半（mouc RSS 378.5MiB>256、mouc 985KB>768KiB、
日志 diff 2.75×>1.5×、运行时 expected 为空、日志 RSS
33.7MiB>Python 12.1MiB）都不阻塞任务程序本身。但 1.0
意味着语言与诊断格式兼容性承诺，以下低成本项应在承诺
前关掉，故建议先做一个短 M10 收尾再打 v1.0.0，而不是
拿 M9 数据直接发版：

**1.0 前必须（M10，全部小项）**
1. 运行时诊断补 `expected`（E_CAP_001 填声明 scope、
   E_BUDGET 填上限描述）——诊断格式是 agent 依赖面，
   1.0 后改格式即破坏兼容，必须在承诺前定版；同步
   SPEC 错误码表与 diag 断言。
2. 发布形态定版：mouc + runtime/mou_rt.h + mou_rt.o
   预编译产物 + 校验和 + changelog（M7 节已定节奏），
   BENCH 数据快照随版；SPEC 升 v1.0 并明写兼容承诺
   范围（错误码只增不改义、诊断字段只增不删）。
3. ARM64 C 后端实测（M7 路线：C 后端先行）——目前只有
   x86-64 实测数据，SPEC 写了 ARM64 可用就必须验过，
   或 1.0 明写仅 Linux x86-64、二选一不许含糊。
4. mem 预算语义在 SPEC/AGENTS 明写「按累计分配计、
   arena 不回收」——日志 RSS 实测证明这是写程序时
   必须知道的模型，不是实现细节；预算声明指导
   （长批处理按累计量估）进 SPEC_FOR_AI。

**1.0 后排期（按收益/成本）**
1. **内存回收**（治 mouc RSS + 日志 RSS 同根，优先级
   最高）：分阶段 arena reset（编译器阶段中间产物、
   批处理逐文件）成本最低先评估；不够再上引用计数/
   GC。验收目标沿用 M7：mouc 自编 RSS ≤256MiB、
   日志 RSS ≤Python 量级。注意 mem 预算计量语义随之
   变化（累计→峰值），属行为变更，changelog 明示。
2. **record update 语法**（治改需求 diff）：加法式
   语法，不动价值语义；字段可赋值动根基，不做。
   验收：日志 mod diff ≤1.5×。
3. **mouc 代码体积专项**（治 985KB）：诊断站点描述符
   表化 + 共享 epilogue/调用序列；收益主要是观感与
   分发体积，不阻塞使用，优先级最低。768KiB 目标
   保留但不设期限，或 1.0 时按实测重定目标并记录
   理由——不许悄悄改口径。
4. 库路径/共享代码：抓取报告任务内联复制的摩擦仍在
   （import 不越主文件目录树）；触发条件同 M7 包管理
   节（第二个真实项目需共享库时先做 vendoring +
   内容哈希），不预先做。

**明确不做（维持 M7/M8 决议）**：包管理器/注册中心、
编排/多 agent、泛型用户定义、trait、match/if-let
（三任务+自举均未证明必要）、字段可赋值。

版本节奏：M9 对应 v0.9.x 复测版（不发新功能），M10
收尾完成打 **v1.0.0**；内存回收与 record update 进
1.1+，均加法式/行为变更明示，不破坏 1.0 承诺。

## M10 收尾（2026-12-20，v1.0.0 前四项全部关闭）

按上节「1.0 前必须」清单实施，不加新语法：

1. **运行时诊断 `expected` 定版**：`E_CAP_001` 填声明的
   capability scope 原文，`E_BUDGET` 填上限描述
   （`cpu_ms <= N` / `mem_mb <= N` / `net_bytes <= N` /
   `<effect> @limit <= N in fn <fn>`；宿主 OOM 且未声明
   mem 时为空）。实现只动 runtime（`mou_panic_expected` /
   `mou_err_result_expected` 捕获通道，与 M8 的 file/line/col
   同路）；编译期诊断（selfhost 与 bootstrap 两边）本来就填
   `expected`，格式未变，自举 A/B 逐字节一致不受影响。
   SPEC 诊断节与错误码表、测试 diag 断言（cap-scope /
   m3 cpu·mem·limit / net_bytes）同步。
2. **发布形态定版**：Makefile `dist` 目标产出
   `dist/moulang-1.0.0-linux-x86_64/`（预编译 `mouc` +
   `runtime/mou_rt.h` + `runtime/mou_rt.o` + README/SPEC/
   CHANGELOG/BENCH/LICENSE + `SHA256SUMS`）与同名 tarball；
   `runtime/` 与 `mouc` 同级即 mouc 的定位约定。新增
   CHANGELOG.md（M0–M10 摘要 + v1.0.0 条目，引用 BENCH.md
   M9 数据快照）；SPEC_FOR_AI 升 v1.0 并明写兼容承诺
   （错误码只增不改义、诊断字段只增不删）；README 加
   安装/分发节。
3. **ARM64 二选一落定**：本机 x86-64、无 qemu-aarch64/交叉
   工具链，未实测；SPEC/README/DESIGN 明写「v1.0 仅
   Linux x86-64，ARM64 C 后端未验证」，并修正 M7 节 ARM64
   路线里预告的 SPEC 措辞（见该节 M10 决议注）。
4. **mem 预算语义定版**：SPEC 预算节明写「按累计分配计、
   arena 不回收」并给长批处理按累计量估的指导；AGENTS.md
   同步一句。

验收：`make test` 全绿、`make selfhost` 完整 A/B 逐字节
一致、`make dist` 产物清单与 `sha256sum -c` 验证（数字见
提交汇报）。tag 与 Release 由协调者验收后打。

## 通用性打磨（第 1 轮：场景覆盖矩阵，2026-12-20）

v1.0.0 后第一轮通用性实测：8 个 agent 日常胶水场景（抓取+
报告、日志批处理、API 数据拼装、文件整理/批量改名、
JSON/CSV 转换、定时检查+diff 告警、文本抽取汇总、子进程
编排）各写一份 Moulang 和一份同输入同输出的 Python，合成
fixture、离线可跑，程序在 scenarios/（通解命名），验证脚本
scenarios/run_scenarios.sh 已接入 make test（stdout 逐字一致
+ 退出码一致 + 副作用差距单独断言）。完整矩阵、逐场景缺口、
探针证据见 SCENARIOS.md。要点：

- 8/8 核心逻辑跑通、输出与 Python 逐字一致；行数合计
  1052 vs 250（4.21×，bench 窄口径任务为 1.60–1.78×，
  差距主要来自 Python 标准库模块）。
- 2 个场景终态不对（S1）：文件整理无 rename/delete 只能
  复制（原件 8/8 留下）；定时检查无跨运行 append（历史
  日志每跑一次截断，实测 2 跑剩 1 行 vs Python 2 行）。
- 其余 S1：net 只有 GET（无 POST/请求头/重定向跟随/响应
  头，本地探针 302 原样返回）；caps 作用域编译期字面量
  （通用工具改不了目标路径/host/命令）；Err 不可达，
  批处理无法 log-and-continue 并报原因。
- S2 手滚项：无正则（文本抽取 8.60× 全场最痛）、JSON
  只进不出（无 stringify/类型查询）、字符串库薄
  （replace/lower/starts_with 缺位，helper 在场景间重复
  手写）、无 CSV/HTML 模块、日期时间只有 epoch 秒、
  proc 无 stdin 管道/env/cwd/并行、stat 无 size/mtime。
- 意外可用但未文档化：io.read("/dev/stdin")、二进制经
  Str 字节透明复制（全字节值 sha256 一致）、Option 存在性
  `m.get(k) != none()`。Bytes 类型无任何操作入口。
- 本轮只记录不补能力。下一轮候选与排序见 SCENARIOS.md
  末节，与 1.1+ 队列（内存回收、record update）并行评估；
  其中 rename/remove/append、result.err、str 小件、
  json.stringify 是小步加法，正则与 net 扩展要单独审计。

## 通用性打磨最终评估（2026-12-20）

五轮打磨后停机标准核对：8 场景全覆盖无「写不出/终态错」
（行数比 4.21×→2.58×→2.13×，SCENARIOS.md）；dogfood 两个
真实工作流跑通（含代理出口 live 抓取，第 5 轮关闭）；
make test 331 PASS、make selfhost 477 PASS A/B 逐字节一致、
CI 绿。

零上下文 A/B（两个子代理同做日志汇总/CSV→JSON/文件整理，
Moulang 侧只给 SPEC_FOR_AI.md，Python 侧老办法）：
- 正确性：两边三件全对、幂等、独立复算一致。
- 墙钟（自报，含工具往返）：Python 合计约 37.5s；
  Moulang 约 23s + 读手册约 13s。量级相当，Moulang 不慢。
- 改错：Python 1 次（重跑覆盖清单，逻辑问题）；Moulang 1 次
  （map.get 方法/模块形式，JSON 诊断 fix_hint 一轮定位）。
- 行数：Python 371 行（含数据构造），Moulang 297 行
  （数据构造用 Python，不计）。口径不同不直接比；
  场景同口径比为 2.13×。
- 权限面：Python 全权限靠自律（--root 传错真移动）；
  Moulang 三件均无 net/proc/clock，文件锁单文件/单目录，
  net_bytes:0。

愿意替代：本地文件/日志/CSV/JSON 批处理、抓取+报告
（含代理出口）、定时检查 diff、文件整理——权限一处可审计、
诊断结构化、运行快 20-30×，代价约 2× 行数，值。
不愿意替代：长批处理大文件（arena 不回收，1M 行内存
1024-2048MB、慢 Python 约 3×）、需要丰富生态库的任务
（图像/ML/浏览器自动化）、交互式探索（无 REPL）、
并行/长驻服务（proc 无并行、超时不可调）。
下一步优先级：内存回收/流式 API > 字符串插值 >
record update > glob/哈希编码。版本：新能力按 minor
记为未发布 1.1，Release 待决定。

## 通用性打磨第 6 轮决议：流式读写 + 原子写/文件锁（2026-12-20）

场景证据先行（探针不进仓库，结论进 SCENARIOS.md 第 6 轮）：
1M 行日志整文件版 C 后端 17.5s、峰值 RSS 2130MiB（Python
逐行版 2.62s/13.2MiB）；200k 行归因：split 本身 93ms/73MiB，
slice+持久化 bump 约 1KB/行（treap 路径拷贝是内存大头），
re.captures 约 12.6µs/行（时间大头）。只加流式 reader 治
不了——逐行分配在 bump 与 re。报告崩溃探针：先截断再逐行
append，SIGKILL 后旧报告消失只剩部分文件；两进程同写一
文件交错撕裂丢行。附带发现权限洞：目录 write 经作用域内
符号链接写出作用域成功（只查父目录 realpath）。

决议（通解）：句柄类型 Reader/Writer/AtomicWriter/Lock
（注册表防伪造、开句柄按声明 scope 复查、每操作扣效应
@limit）；借用行/chunk 视图为唯一值语义寿命例外（文档
明写，str.copy 保留）；next_lines chunk 为长批处理入口
（next_line 装箱成本明示）；slice/trim/split/re 捕获视图
化；map 原地更新（别名代价明示，持久化版保留）；scratch
计量改为驻留口径；原子写同目录临时+fsync+rename、未
commit 退出清理（显式调用点，无 atexit——asm 后端无
crtbegin）；flock 锁、锁文件不删、末段符号链接拒绝；
目录写末段符号链接收紧（行为变更，CHANGELOG 明示）。
不加并发/异步/长驻/GUI。

复测（BENCH.md 第 6 轮节）：1M 行同数据同输出，流式固定
列版 asm 1.44s/24.1MiB、C 0.89s/12.3MiB、mem_mb 16 通过，
Python 2.85s/13.0MiB——长批处理从「不愿意替代」移到
「愿意替代（固定列/分块形态）」；逐行 re.captures 形态仍
输（12.5s/375MiB），下一步若治是 captures 借用/复用而非
流式。剩余不愿意替代：生态库、交互探索、并行/长驻。
版本记未发布 1.2（1.1 内容已在 master 未发版，发版决定
不在本轮）。

## 通用性打磨第 7 轮决议：net 重试/限速 + 分页（2026-12-20）

场景证据先行（探针不进仓库，结论进 SCENARIOS.md 第 7 轮）：
flaky 端点（500/500/200）与三页游标 API 是 agent 胶水标配，
但语言无 sleep、clock.now 只有秒粒度，退避只能忙等烧
cpu_ms 预算，限速无从强制，分页终止/防环每处手滚；
且 Option<Response> 无可构造 fallback，option.or 写不出
（try_lock 的 Option<Lock> 同病，旧测试靠已有 lk 兜底）。

决议（通解）：语言无闭包，重试不能包任意操作，策略挂
net 能力句柄 NetSession（注册表防伪造、每 attempt 复查
scope、策略开会话时校验 fail-closed E_NET_002）；限速为
请求开始间隔（跨调用/分页/重试）；退避指数+等抖动
（[封顶/2,封顶]，保证最小等待、测试可断言），Retry-After
整数秒抬高但封顶 max_delay；每次 attempt 扣 @limit 与
net_bytes（与 one-shot 同口径），deadline 为单操作墙钟
预算，超预算 E_BUDGET 立即停，attempt 用尽返回最后结果。
Pager 句柄两种形态：游标（模板占位+点分 JSON 字段）与
页码（items 空数组结束）；max_pages/max_bytes 为预算
（超限不交付该页、不静默截断），游标重复检测拒绝环路，
非 2xx/形状不符 E_NET_003 进失败态。配套 clock.now_ms/
sleep_ms 与 option.unwrap。明确不做：连接复用/并发、
Link 头游标、Retry-After HTTP-date、非 JSON 分页体。
版本续记未发布 1.2。

## 通用性打磨第 8 轮决议：哈希/编码 + glob/目录递归（2026-12-20）

场景证据先行（探针不进仓库，结论进 SCENARIOS.md 第 8 轮）：
`hash.sha256`/`enc.base64_encode`/`enc.url_encode` 编译期
E_SEMA_001（模块不存在），`IoReadDir.glob/walk` E_SEMA_006；
此前下载校验靠 proc 外部 sha256sum（多一个 proc cap + 临时
文件），查询串百分号转义手写，递归找文件靠 list_dir+stat
手滚且 stat 跟随链接、环路无防护。

决议（通解）：纯函数模块 hash/enc/glob（无效应、无 cap，
契约里可用）；摘要一律小写 hex（checksum 文件形），
md5/sha1 只作旧兼容并明示，HMAC 给签名场景（sha256 默认、
sha1 旧 API），base64 形签名用 hex_decode 组合而非再加
API 变体。解码严格且结构化报错（E_ENC_001 带偏移）：
空白不跳过、字母表不混用、padding 位规范——签名/校验
场景里宽容解码等于多义。url 编码取 RFC 3986 分量形
（空格 %20），解码接受 form 的 `+` 并明示不对称。解码
产出字节透明 Str（含 NUL，与 io/net body 同口径），
SPEC 的 NUL 禁令收窄为字面量。glob 只做纯匹配
（`*`/`?`/`[...]` 分量内、`?` 按码点、`**` 整分量零到
多分量、非法 pattern E_GLOB_001、DP 无回溯），递归
列目录挂 IoReadDir.walk（作用域相对路径可直接喂
read/rename）：深度是搜索界不报错、条数是预算超限
E_BUDGET 无部分列表（同 Pager 不静默截断），符号链接
只列不跟（环路/逃逸一并关掉），起始包含复查同 list_dir
并对 fd 复查 realpath、下钻 O_NOFOLLOW 防中途换链接。
不做：cap.glob 便利组合（walk+glob.match 已组合，一种
操作一个入口）、字符类转义、隐藏文件特例、并发遍历。
版本续记未发布 1.2。

## v1.2.0 收尾评估（2026-12-20）

六项真缺口（流式、原子写+锁、重试/限速、分页、哈希/
编码、glob/递归）补完后收尾复测，原未发布 1.1（第
1–5 轮）与 1.2（第 6–8 轮）合并定版 v1.2.0。

场景矩阵复测（`sh scenarios/run_scenarios.sh`，同输入
同输出对 Python，stdout 逐字一致 + 退出码一致 + 副作用
断言）：原 8 场景 8/8 通过，行数 533 vs 250（2.13×，
与第 3 轮定版数相同——第 6–8 轮补能力面，场景程序
未再缩行）；含第 6 轮新增 stream_log 共 9 场景 9/9，
621 vs 300（2.07×）。逐场景行数比：file_organize
1.64×、log_batch 1.77×、stream_log 1.76×、watch_diff
2.03×、csv_json_convert 2.12×、api_merge 2.28×、
fetch_report 2.38×、proc_orchestrate 2.61×、
text_extract 2.85×。全量验收：make test 382 PASS /
0 FAIL（含场景矩阵、ASan/UBSan、双后端 parity、自举
子集 124 PASS），make selfhost 551 PASS A/B 逐字节
一致，CI（push master）绿。

愿意替代（在第 5 轮评估基础上扩）：本地文件/日志/
CSV/JSON 批处理、抓取+报告（含代理出口）、定时检查
diff、文件整理；新增——长批处理大文件的固定列/分块
流式形态（1M 行 asm 1.44s/24.1MiB、C 0.89s/12.3MiB，
Python 2.85s/13.0MiB，mem_mb 16 通过）、需要崩溃安全
落盘与多进程互斥的报告/计数（原子写+flock）、flaky
API 抓取（会话重试/退避/限速/分页，预算与环路保护）、
下载校验/请求签名/编码转换（hash/enc，不再 proc 调
外部 sha256sum）、递归找文件（walk+glob.match，链接
不跟、条数预算）。理由不变：权限一处可审计、诊断
结构化、运行快，代价约 2× 行数，值。

不愿意替代（如实）：逐行 re.captures 形态的长批处理
仍输——1M 行 12.5s/375MiB vs Python 2.85s/13.0MiB
（捕获表逐行分配未治，下一步若治是 captures 借用/
复用）；整文件读入 + 持久化 map bump 的旧形态仍按
累计分配吃内存（程序值 arena 不回收）；需要丰富生态
库的任务（图像/ML/浏览器自动化、压缩/zip、SQLite，
只能 proc 绕）；交互式探索（无 REPL）；并行/长驻
服务（proc 无并行、超时不可调、无连接复用/并发）；
字符串插值与 record update 仍缺（行数比压不下
2× 的主要剩余项）。平台仅 Linux x86-64，ARM64
未验证不承诺。

## v1.2.1（2026-12-21）：PR #1 合并

NineStars-H 的 PR #1「Tier 1 runtime regex/stdlib/IO and
selfhost compiler optimizations」审阅通过后合并
（a790544，保留合并记录）。内容：正则引擎元数据预计算+
稀疏活跃集+单遍 anchored captures、分配/Str/List/Map/IO
快路径、selfhost 编译器 Map 化查找与批量 emit；附带
可移植性与边界修复（去 __builtin_popcount/ctz、JSON 数值
边界检查、-fwrapv 双后端溢出一致等）。权限面未削弱
（io containment 等价、无新增能力面），诊断与错误码不变。

合并后复测（BENCH.md「v1.2.1 复测」）：1M 行逐行
re.captures C 后端 2.6s/308MiB、asm 3.1s/389MiB，
Python 同数据 3.1s/13MiB——v1.2.0 评估里「逐行
re.captures 仍输 12.5s」的时间结论过时，现同量级；
内存仍输（捕获累计分配），该形态 mem_mb 按累计声明
不变。自编译 1.14–1.21s/272MiB（此前 432MiB），
256MiB 目标仍未达。验收：make test 382 PASS、
make selfhost 551 PASS A/B 逐字节一致、CI 绿。

## v1.3.0（2026-12-21 每日进化）：字符串插值 + record update

扩张路线近程头号项（行数比压不下 2× 的主因、日志改需求
diff 2.75× 的根因结构体线程化）。政策口径按 2026-12-21
凌晨拍板：插值 `f"...{expr}..."` 只许标量、record update
`{..r, field: v}`。

决议（通解）：插值在 lexer 层脱糖为 `"lit" + (expr).str`
拼接链（for-in 的 parser 脱糖同先例），parser/sema/codegen
零新节点；`.str` 扩到 Str 恒等（结构体名为 str/len 的字段
优先，顺手修 asm/C codegen 对 struct str 字段误发
mou_int_str 的存量 bug）。插值段递归 lex 并以空白前缀对齐
位置，诊断指向 `{`；`{{`/`}}` 字面花括号，孤 `}`/空
`{}`/未闭合新码 E_LEX_005；无格式规格，插值内字符串引号
不转义。非标量插值 E_SEMA_006 且 fix_hint 明说标量限定。
record update 是新 AST 节点（kind 33）：类型由基值决定、
基值只求值一次（C statement-expression 临时量 / asm 盒
拷贝 + override 字段 store）、override 书写序求值；未知/
重复/类型诊断与 struct_lit 同码同形，基值非结构体
E_SEMA_010。selfhost 与 bootstrap 双写镜像，A/B/boot
逐字节对等不破（对等契约放宽决议本次未启用——双写成本
可控时保持强保证）。

证据：tests/m17_interp_update.mou 双后端自检（标量/转义/
嵌套/字段 str/record 拷贝-覆盖-链/嵌套结构体/10 字段/
基值求值一次标记行精确比对）+ 8 个 err 文件进 make
test 与自举 AST 对等；场景 9 程序报告拼装改插值，
621→614 行（2.07×→2.05×，同输出对 Python 不变）；
bench logstats 改 record update 线程化 + 插值报告，
warn 改需求 diff +10/-3（11）→+6/-2（8），对 Python
+4/-0 由 2.75× 降到 2.0×（bench --quick 等价断言全过；
仍输：struct 声明与初始化两处显式字段表是语言的审计面，
不为 diff 让步）。验收：make test 419 PASS、make
selfhost 607 PASS A/B 逐字节一致。下一步仍按路线：
内存回收（mem_peak_mb 双口径）> moufmt > LSP。

## v1.4.0（2026-12-22 每日进化）：保守式 mark-sweep GC

路线头号项「内存回收」落地，运行时层实现，语言面零变化
（无新语法/错误码，权限模型不动）。决议：保守式 mark-sweep
而非引用计数/精确 GC——值不可变、指针不隐藏（无 xor/偏移
编码）、无线程、长驻注册表要么是全局要么显式扫描
（deferred/limit 的 malloc 数组），保守扫描在此 sound，
假阳性只保留。根：setjmp 寄存器 + 栈（pthread 栈界）+
可写全局（__data_start.._end，含句柄链表头、written_paths、
interned 表）+ 上述注册表；内部指针（str.slice 视图）经
分配索引二分查找保活整块，精确载荷指针走起点哈希快路径。
每分配 16B 头（容量 + GC 状态）；死分配进 4 类/倍频程
size-class free list（与 scratch 共用），整块死亡归还 OS。
触发：驻留越阈值（初始 8MiB，之后驻留 + max(8MiB, 活集/2)）
或 bump 将超 mem_mb 时先回收再判。mem_mb 口径不变（arena
驻留），只是驻留现在会真的降：复用不计数、归还扣减——
2026-12-21 拍的「mem_mb 累计不动 + 新增 mem_peak_mb」因此
不再需要：mem_mb 本身已是峰值驻留口径，不新增字段（此为
对先前政策的修订，理由在此明示）。宿主逃生口 MOU_GC=off /
MOU_GC_THRESHOLD_KB / MOU_GC_STATS；ASan 构建自动关回收
（栈 redzone 不可扫）。证据与输项（自编译时间 +76%、
RSS 283→221MiB 破 256 目标；churn RSS 197→41–55MiB、
mem_mb 32 通过）见 BENCH.md v1.4 节；回归
tests/m18_gc_churn.mou 双后端 + 小阈值强压。下一步仍按
路线：moufmt > LSP；增量/分代回收治自编译时间代价，
排在 moufmt 之后评估。

## v1.5.0（2026-12-23 每日进化）：moufmt 格式化

路线下一项工具链。`mouc fmt [--check] [-w|--write] file...`
（`-` 读 stdin 格式化到 stdout；--check 逐行列出会变的文件、
有则退出 1；-w 原地写回）。决议：token 流重排而非 AST 打印
——编译器 lexer 把 f-string 脱糖成拼接且丢注释，AST 打印
必然丢这两样；fmt 因此自带原始扫描（selfhost/fmt.mou，
注释与 f-string 为单个原子 token、字符串/数字/标识符文本
永不改写），只改 token 间空白，token 序列等价由构造保证。
格式化前先过真 lexer/parser（不解析 import、不做 sema），
语法无效文件以编译器自身诊断拒绝（单行 JSON、原错误码），
语义错误不挡格式化。风格以仓库现有代码采样为准：2 空格
缩进、续行多一级、`} else {` 同行、运算符/逗号/冒号规范
间距、空行至多一、行尾无空白、末尾单换行、超 80 列
（按字节计）在括号内逗号后或顶层二元运算符后折行。
作者断行其余保留：单行块不展开、已折行不合并（输项：
把一整段挤在一行的代码 fmt 只修间距不重排结构；对齐式
续行会被收成统一续行缩进；无候选折点的超长行如长字符串
字面量原样保留）。权限面不扩：写回走既有
io.write_dir(".") 能力、逐调用 containment 复查，工作目录
树外文件拒绝写回（E_IO_001，明示）；读走既有
io.read_dir("/")。fmt 只进 selfhost，bootstrap 存档无此
命令；通用 usage 文案因此不动（cli parity 逐字节比对
bootstrap），fmt 自带 usage。对等契约按 2026-12-21 政策：
A==B 不动点 + 行为对等，make selfhost 全量仍绿。

证据：tests/run_fmt.sh 进 make test——全仓 115 个 .mou
文件（107 个可格式化：幂等 + 独立 tokenizer 验 token 序列
逐字等价 + 原文件可编译时 AST 等价；8 个语法无效 err 文件
被 JSON 诊断拒绝）+ 7 项 CLI 行为（--check/-w/stdin/usage/
写回越界拒绝），共 122 PASS。dogfood：全仓一次性格式化
27 个文件、+797/-658 行（净 +139 行，折行所致；场景程序
总行数仍 614 不变），格式化后 make test 544 PASS、
make selfhost 613 PASS A/B 逐字节一致。下一步仍按路线：
LSP；增量/分代回收与 fmt 结构重排（展开单行块）排其后评估。

## v1.6.0（2026-12-24 每日进化）：极简 LSP + 诊断捕获

路线下一项工具链。`mouc lsp`：stdio 上的 Language Server
（JSON-RPC，Content-Length 分帧，大小写不敏感、忽略
Content-Type、CRLF），selfhost/lsp.mou 用 Moulang 自己写
（同 fmt 先例；bootstrap 存档无此命令，通用 usage 不动
保 cli parity）。方法面：initialize（textDocumentSync=1
全量、documentFormattingProvider、documentSymbolProvider、
serverInfo 带版本）、initialized、shutdown（回 null，之后
请求 -32600）、exit（shutdown 后 0、未 shutdown 1）、未知
请求 -32601、未知通知与 $/cancelRequest 忽略、initialize
前请求 -32002。didOpen/didChange（全量）/didClose 维护
打开文档表，每次 open/change 跑真 lexer/parser/sema，
publishDiagnostics 带 version，didClose 发空诊断清除；
formatting 复用 fmt 核心返回单个全文档 TextEdit；
documentSymbol 给顶层 program/struct/fn（kind 2/23/12）。

核心架构改动先行：编译器诊断从致命退出改成可捕获的值。
现状 dg_fatal 打印单行 JSON 后 sys.exit(1)，sema 的
sm_diag 直写 stderr 且 20 错误退出；LSP 长驻进程必须对
坏文档报诊断后继续服务。决议：cap 标志值线程化——
lexer 返回 LXR{diags}（首错即返回）、parser 的 PS 带
diags 且首错跳 EOF（ps_advance 在 EOF 钳制、后续 expect
返回 dummy、两个 !check('}') 循环加 diags 守卫，防死
循环）、loader 的 Err 携带 dg_encode 编码的诊断、sema
的 SS 累积 diags（保留前 20 条，镜像 CLI 打印 20 条后
退出的截止，之后丢弃但继续遍历有限 AST）、fmt 返回
FMR{diags}。cap=0 的普通 CLI 模式行为逐字节不变：同
诊断 JSON、同退出码、同顺序，make test / make selfhost
既有断言即证据，未改测试迁就。明确不用 setjmp/长跳转、
哨兵文件、子进程重跑自己；不新增 proc 或任何能力面，
权限模型（capabilities 显式传递、逐调用复查）不削弱：
stdin 走既有 io.read_dir("/") 的 dev/stdin Reader，
stdout 走 io.write("/dev/stdout")，源码走既有读 cap。
build 路径的 dg_fatal（E_BUILD_*、vm_validate）不进捕获
面，LSP 永不调用，仍是 CLI 致命诊断。

记录的选择：expected/fix_hint/candidates/chain 拼进
LSP diagnostic message（不做 relatedInformation）；
range 由 1-based 字节列换算 UTF-16 code units（BMP
中文 1 unit、astral 2 units，测试覆盖），end = start+1；
severity error=1、warning=2；只把属于该文档的诊断发到
其 URI，import 文件的诊断发布到该文件自己的 file URI，
消失时发空诊断清除（逐文档记 published 表）；主文档
用内存文本、import 读磁盘，导入约束（目录树内、realpath
复查）与 CLI 相同；非 file URI（untitled:）可打开检查
但 import 不解析，报 E_IMPORT_001 并明示保存为文件；
file URI 百分号解码含中文路径；formatting 对语法无效
文档返回空数组（不回 error）；畸形 JSON 回 -32700 并
继续服务，缺失/非法/超大（>16MiB）Content-Length 是
不可恢复分帧错误，回 -32700 后退出 1；EOF 无 exit
通知按未 shutdown 退出 1（已 shutdown 为 0）。

预算评估：mouc 程序 budget cpu_ms 600000 不动——它是
进程 CPU 时间（CLOCK_PROCESS_CPUTIME_ID），空闲等输入
不烧；代价是会话累计检查 CPU 上限 600s，记为已知输项。
调 budget 会影响所有模式且无场景证据，不悄悄改语义。

证据：tests/run_lsp.sh（python3 客户端驱动真实
./mouc lsp）进 make test，28 PASS：握手与 capabilities、
好文档零诊断、语法错 code/位置、语义错、didChange
修复清空、import 诊断 URI、中文路径 import、untitled
import 诊断、UTF-16 astral 列、formatting 可应用且
幂等、语法无效 formatting 空数组、documentSymbol、
未知方法 -32601、畸形 JSON 后存活、err 语料 36 文件
全量过捕获模式不挂不死、多文档（含坏文档）进程存活、
shutdown/exit 退出码、坏分帧/超大消息 prompt 退出。
dogfood：打开 selfhost/main.mou（真实大文件 + 全部
import）零诊断、18 个顶层符号。验收：make test
573 PASS、make selfhost 613 PASS A/B 逐字节一致。
真用：当日另用 Moulang 写本地仓库统计脚本（近 30 提交
作者/文件分布，留本地不进仓库），撞到三处摩擦——
Result 无 or/unwrap_or（容错默认值形态无入口，与
Option 不对称）、无 str.rfind、模块函数误写时 fix_hint
整段倒标准库目录且不提示方法形；加上本轮 LSP 撞到的
Reader.read_chunk 精确填充语义（header 被迫逐字节读，
无「有多少读多少」的流式读入口），四处都记为语言优化
候选证据，本轮不顺手改语言面。

输项如实：只全量同步（无增量）；无 hover/completion/
definition/references；单线程顺序处理，一份大文档检查
期间不响应其他请求；无 workspace 文件监听，import
文件在磁盘变化后要等主文档下一次 open/change 才重查；
诊断 range end 是 start+1 的近似（无 token 长度信息）；
会话 600s CPU 上限；header 逐字节读（小，但每字节一次
read_chunk 调用）。下一步按路线评估：增量/分代回收治
自编译时间、fmt 结构重排、以及上述摩擦（Result.or、
str.rfind、read_chunk 非阻塞形）哪个先有场景证据。

## PR #2 合并记录（2026-12-25）

NineStars-H 的性能与安全修复（b2578bc）rebase 到 v1.6.0
后合并（e3110a3）。内容：map 新键插入拷贝 key 字节
（borrowed 视图作 key 跨缓冲复用不失效，真 bug 修复）；
mou_alloc_uninit 溢出防护；re.captures_borrowed 借用
视图零 GC/arena 分配（下次调用使上次结果失效，保留先
str.copy，语义已同步 SPEC_FOR_AI.md）；两后端函数
预扫描省叶子开销、诊断表去重、无失败模块调用消除。
验收（隔离克隆复跑）：make test 零 FAIL（fmt 124/0、
lsp 28、m19 8/8、selfhost A==B），make selfhost
289/0，Stage-2 mouc 体积 -23.5% 与声称逐字一致。

## v1.7.0（2026-12-25 每日进化）：包管理第一步——vendoring + 哈希锁

路线下一项工具链，执行 M8 节的既定决议：先 vendoring + 内容
哈希锁定，不做注册中心。`mouc vendor [--check]`（selfhost/
vendor.mou，Moulang 写，bootstrap 无此命令，通用 usage 不动）。
项目根 `mou.json` 声明路径依赖
`{"dependencies": {"libx": {"path": "../libx"}}}`；sync 把每个
依赖的全部 `.mou` 按相对布局原子拷进 `vendor/<name>/`，写
`mou.lock.json`（version 1、每包 source 原样 + 每文件 sha256，
键排序 pretty 输出、确定性字节）。重跑即同步：变更重写、
`vendor/<name>/` 内 stale 文件删除、manifest 删掉的依赖按旧锁
清目录。`--check` 只验 vendor 树↔锁 + manifest↔锁（缺失/被改/
多余逐条 E_VENDOR_003、退出 1），不要求依赖源码在场——新鲜
clone 能自检；源码漂移靠重跑 sync 看锁 diff，不在 check 里
偷偷比源（源不在场时语义必须不变）。

决议与边界：①只路径依赖，无 git/网络抓取——mouc 能力面
net_bytes 0、proc 仅 cc/as/ld，为抓包扩 proc/net 是权限面
扩张，需单独场景证明，不顺手做；②无版本解析/传递依赖——
模块仍是平铺合并、无命名空间，依赖的依赖靠它自己的文件
布局或在 manifest 里平铺声明，命名冲突仍由 sema 重声明
诊断兜底；③只拷 .mou（非源码资产不进 vendor）；④符号链接
的 .mou 拒绝（E_VENDOR_002，realpath 对比识别，stat 跟随
链接查不出）——锁里哈希的必须正是拷入的字节；⑤名字限
`[a-z][a-z0-9_-]*`（名字即目录名，防路径注入）；⑥权限面
不变：源经 io.read_dir("/") 读、写经 io.write_dir(".") 逐
调用 containment 复查，永不写出项目树；prune 只动
vendor/<name> 内文件、删依赖只认旧锁名单。

证据：tests/run_vendor.sh 进 make test，19 PASS——sync 拷贝
（含子目录、非 .mou 不拷）、锁哈希与 sha256sum 对上、幂等
（锁逐字节不变）、vendored import 真 build+run、篡改/多余/
缺失 check 逐项抓、stale 删除、源不在场 check 通过、删依赖
清目录、坏名/坏源/符号链接/无 manifest 错误码、usage 退出 2。
验收 make test 全绿、make selfhost A==B 289/0。输项如实：
无版本/传递依赖/注册中心/网络抓取；check 不比源；依赖内
同名顶层符号跨包冲突无命名空间隔离（平铺合并固有）；vendor
目录内手放的非 .mou 文件 sync 时会被 prune（vendor/<name>
是受管目录）。下一步评估：增量/分代回收、fmt 结构重排、
摩擦项（Result.or、str.rfind、read_chunk 非阻塞形），或
git 依赖（先场景证明再扩 proc 能力）。

## v1.8.0（2026-12-26 每日进化）：分代回收

决议：执行 v1.4 节留的后续方向与 v1.7 节下一步评估第一项
（增量/分代回收），选分代不选增量——值不可变使新分配只
指向更老分配，老→young 边只能由改写老分配产生，审计面
可枚举；增量要改标记状态机与全部 root 扫描节奏，风险面
更大。设计：16 字节头 state 扩展（0 young / 1 young 已标记
将晋升 / 2 free list / 3 old / 4 old dirty 已记住 / 5 major
已标记 / 6 young root-held）。minor 只标记 young：根为
栈/寄存器、可写全局、deferred 注册表（entries + 每 entry
的 captures 数组 + 运行中 check 的 malloc entries 缓冲）、
limit frames、io/net handle 注册表（逐 handle payload）、
remembered set；young 索引基数排序 + exact-start hash，
内部指针（slice 视图）二分查找保活整块；幸存者晋升 old，
死 young 进 free list。major 即 v1.4 全量 mark-sweep，
幸存者全 old，整块死亡归还只在此发生。触发：minor 看
young 分配量超自适应上限 max(8MiB, young-live/2,
old-live/4) 封顶 64MiB；major 看晋升量超 max(16MiB,
old-live/2)，或 remembered set / young list OOM，或 mem_mb
压力下 minor 后仍不够（先 minor、重试、再 major、再重试、
才 panic，预算语义与全量回收一致）。MOU_GC_THRESHOLD_KB
改钉 minor 上限，测试仍能强制频繁回收；MOU_GC_STATS 保留
live/resident/threshold 字段含义并扩展 kind/promoted/old
（minor 的 live 是 young 活集）。

审计（老→young 路径逐处，结论同步写在 runtime 头部注释）：
写屏障 gc_write_barrier（老容器 state 3→4 登记 remembered
set，下轮 minor 扫其 payload 后清除；已 scratch-free/复用
的 stale 条目 state!=4 跳过，只保留不误回收）覆盖：map
treap 节点全部改写（persistent put/bump/remove/merge path
copy、put_in_place/bump_in_place 原地 relink 与值覆写、
旋转两节点、新 leaf key copy）、list items 数组（push/
push_scratch 余量追加、sort/sort_by 结果）、intern 表槽
插入与 rehash 链改写（表扫描只标槽头，每条 relink 的
entry 自身登记）、json 树 node/keys/vals（parse builder、
put、array、items 结果）、map keys/values 结果数组、regex
AST 子链接、proc argv/envp/candidates 数组、net pager
seen 数组追加（handle 扫描标数组、不标老数组后的 cursor
串）、asm map put_in_place/bump_in_place 复用旧 header box
原地写新 root。显式扫描覆盖：deferred captures（构造期
靠 root-held，见下）、handle 全部缓冲（reader/writer/
chunk_items 视图/pager cursor/session cap 串）、limit
frames（无 arena 指针仍扫）。全局扫描覆盖：全局变量、
written_paths、re cache/pool/pike、captures_borrowed 静态
items、json_sort_keys_ctx、intern 表头。root-held 规则：
仅栈/寄存器可达的 young 幸存者不晋升、留 young 下轮重扫，
同时被堆/全局/注册表可达的才晋升——覆盖生成代码构造
窗口（C 后端 struct _bs 数组与 deferred _dc 数组逐字段
boxing 填充，嵌套字段会分配、窗口期只有栈槽引用），也
覆盖 runtime builder 局部持有期；构造完成存入堆后由写
屏障接管。scratch 存指针者即上述屏障点 + chunk_items +
sort/unique/glob/keys_by_value 临时结构（持有源容器仍可达
的副本/视图，且在下一次可能回收的分配前 scratch-free 或
源仍为根）；其余 scratch 为字节/整数。slice 视图两向：
young 视图在老容器靠屏障/dirty 扫描的内部指针查找保活
基块，old 视图指 young 基块靠改写屏障或构造期 root-held。

证据：tests/m20_gc_generational.mou 新增进 make test——
先建大 map/list/struct 熬过回收晋升，再 put_in_place 覆写
与插入、bump_in_place、list.push 余量、intern 新串（部分
仅 intern 表持有）、young/old slice 视图存老 map、json
parse 后 churn 再 put、reader handle 跨 churn 读长行、
deferred capture 跨 churn，最后同尺寸 churn 覆写验证并
以小 mem_mb 压 old 垃圾 major 回收；双后端 plain +
MOU_GC_THRESHOLD_KB=64 全过。敏感性：临时禁用写屏障后
asm 钉阈值直接崩溃，证明测试真压 remembered set。开发中
审计漏边三处均由自编译崩溃定位并修复（intern rehash 链、
deferred 运行中 entries 缓冲、asm map header box 复用），
net seen 数组为审计补项。自编译同机 3 轮中位：GC 开
2.35s / RSS 约 249MiB（v1.7 约 2.7–3.0s / 约 318MiB），
GC 关 1.42s / 359MiB；22 minor + 4 major（v1.7 为 9 次
全量）。make test 617 PASS 全绿，make selfhost A==B
292/0。输项如实：GC 开仍比关慢约 65%——编译器活集大且
young 幸存者大半晋升，minor 仍付根扫描 + 幸存者标记；
old 垃圾驻留到 major，峰值 RSS 高于理想分代；root-held
幸存者每轮 minor 重扫 payload（靠自适应上限摊销）；钉小
阈值时 minor 频率极高、编译明显变慢（仅测试用途）。
下一步评估：fmt 结构重排、摩擦项（Result.or、str.rfind、
read_chunk 非阻塞形）、git 依赖（先场景证明），或 major
增量化（活集继续涨时再议）。

## v1.9.0（2026-12-27 每日进化）：moufmt 结构重排

决议：执行 v1.5/v1.8 节留的「fmt 结构重排（展开单行块）」。
场景证据：v1.5 的 token 流重排只修间距，多语句挤在一行的块
（如一行 fn 体含 let+if+return）fmt 后仍挤一行；全仓 121 个
.mou 中 1147 行含非空单行 {...}，大半是仓库惯用的单语句
一行块（if cond { return x }、fn f() -> Int { return 1 }、
struct 声明、budget 一行），所以规则只治多语句挤压、不全
展开，保住现有风格。规则：「块」只指语句块（fn 函数体、
if/else/while/for 的体），struct 声明/字面量、record
update、program/budget/caps 块不展开、行为保持 v1.5 现状。
语句块顶层含 ≥2 条语句、或含一条带块的嵌套语句
（if/while/for）时强制展开：{ 在行尾、每条语句各自起一行
（缩进 +1 级）、} 独占一行回基缩进，} else { 同行，嵌套
递归同规则。单语句块可保持内联；作者已写多行的单语句块
保持多行——只展开挤压、永不合并作者断行。展开块内相邻
语句永不共行；顶层多个声明（import/program/struct/fn）
挤在一行时各另起一行。注释保留：独立注释独占一行、语句
尾随注释留该语句行；分号 token 保留，a; b 展开两行。

实现：token 层递归扫描（selfhost/fmt.mou 的 fm_scan_*，
镜像 parser 上下文分类 brace 与语句边界：fn 契约
effects/requires/ensures 之后才是函数体、struct 字面量靠
大写名+{、record update 靠 { ..、泛型只在类型位、@limit
在 effects 括号内跳过、f-string 原子 token），只记录
强制断行位置，布局阶段与作者断行取或；token 等价仍由
构造保证。附带修 fm_indents：{ 后跟尾随注释不再把块括号
误判为续行括号（两层 { // 注释 嵌套时内层缩进少一级）。
硬约束不变：token 序列逐字等价、幂等、AST 等价；语法
无效仍以编译器诊断拒绝、语义错误不挡格式化；权限面
不扩（写回仍 io.write_dir(".") containment）；bootstrap
不动；CLI 诊断逐字节不变；语言面/语义零变化。LSP
formatting 复用 fmt 核心自动获得新行为，现有 LSP 测试
期望（单语句内联）不变、无需改。

证据：tests/run_fmt.sh 新增 19 项结构用例（挤压的
fn/if-else/while/for 展开、嵌套、单语句内联保留、多行
单语句不合并、struct 字面量与 record update 不展开、
caps/budget 不变、注释与分号、顶层声明分离、契约头、
泛型与条件中 struct 字面量、require/ensure、空块与
纯注释块、空行保留；每项精确输出 + 幂等），fmt 套件
145 PASS（119 语料 + 7 CLI + 19 结构）。dogfood 全仓
fmt -w：111 个可格式化文件改动 4 个、+207/-119 行
（净 +88），其中结构展开 3 个 selfhost 文件 +203/-115
（多为 kind = N plen = 2、helper = ... helper_args = N
这类两赋值挤一行被拆开），tests/m20 的 4 行是 v1.5
规则下既有续行缩进漂移、非本次结构改动；之后
fmt --check 全仓干净（8 个语法无效 err 文件仍被诊断
拒绝）。make test 全绿（634 PASS、0 FAIL），make
selfhost A==B 292/0 逐字节一致。输项如实：单语句块
仍可挤一行（惯例保留，非缺陷）；长单语句仍靠 80 列
折行、无折点的超长行原样；{ 后尾随注释留在 { 行
（不算独立注释独占行）；@limit 前空格（sys @limit=3）
是 v1.5 既有间距、本次未动；语言无 else-if 语法
（else 后直接跟块，else if 被 parser 拒绝），
} else if 同行规则无适用输入。下一步评估：摩擦项
（Result.or、str.rfind、read_chunk 非阻塞形）、git
依赖（先场景证明），或 major 增量化。

## v1.10.0（2026-12-28 每日进化）：LSP hover + go-to-definition

决议：执行 v1.6 节留的输项（无 hover/completion/definition）
中的 hover 与 definition，completion 继续留作输项。场景：
编辑器/agent 在 .mou 文件里把光标放在标识符上，hover 显示
声明签名、definition 跳到声明处。验收标准先行钉死：fn 签名
含 effects/requires/ensures 头、struct/program 声明、局部
let/mut/参数的类型标注、for 变量；definition 覆盖同文件
顶层 fn/struct/program、局部变量/参数、import（含传递
import）文件中的顶层声明并返回该文件 URI+位置；initialize
capabilities 声明 hoverProvider 与 definitionProvider；
光标不在标识符上/符号未知/文档未打开时 hover 与 definition
都返回 null（钉死为 null 而非空数组），不崩不杀 server；
位置换算与诊断一致（UTF-16 character ↔ 字节列，中文行
覆盖）；不扩权限面（import 只走既有 io.read_dir("/") 读
路径）、语言面/语义/诊断/CLI 逐字节不变、bootstrap 不动。

实现：selfhost/lsp.mou 新增 ls_resolve，AST + token 扫描
混合（AST 有声明结构与位置、token 定光标词与分类）。主文档
以 cap=1 lex+parse（同 documentSymbol）；光标 token 须为
标识符或上下文关键字且文本与源码字节一致（拒 f-string
合成 token 的同位假象），字符串/注释里无标识符 token，
天然不误报。token 按 AST 节点位置分类：声明处（fn/struct/
program/param/let/mut/for 名字，名字位置由关键字后源码
间隙扫描定，合成的 _for_xs_N/_for_i_N 因名字与源码不符
自动排除）、类型名/struct 字面量名（按 struct 解析）、
标识符使用；字段名/方法名（'.' 后，record update 的
..base 除外）、effect 名、budget/caps 段名、require/ensure
语句关键字、无对应节点的标识符（如 @limit 的 limit）一律
null。标识符使用先走作用域行走：fn 参数（含契约头可见、
参数表内不可见）→ 块内 let/mut/for 按序入环境、内层优先，
遮蔽与语言一致；let 在自身语句之后才可见、初始化器里看
外层同名，for 变量从循环体首语句起可见、iterable 里看
外层同名。节点无结束位置，行走用「下一兄弟/下一顶层
声明/EOF」作区域界，间隙里不可能有标识符 token。顶层
fn/struct 同文件先行，未命中再走 loader 合并声明表
（mn_load_program_cap，import 约束与磁盘读与诊断同路，
传递 import 自然覆盖）；program 只在声明处解析（代码中
无引用形态）。hover 文本为声明原文：fn 头截到函数体
'{'（含 effects/requires/ensures）、struct/program 整块
原文、param/let/mut 带写明的类型标注（无标注不编造推断
类型）、for 变量为 "for <name>"；markdown 代码块 + 光标
token range。definition 返回单个 Location（声明名字
range）。语法无效文档、未知符号、未打开文档、位置越界
都回 null；untitled 文档本地解析照常、import 不解析
（与诊断一致）。

证据：tests/run_lsp.py 新增 25 项（capabilities 声明、
fn 签名含契约头、同文件 definition、struct 类型标注与
字面量、param/let/mut/for、program、import 与传递 import
的 fn/struct definition、遮蔽内/外/初始化器、for
iterable 看外层、字段/方法/字符串内/注释内 null、中文+
astral 行上 hover/definition、未知符号/关键字/未打开
null 后存活），LSP 套件 53 PASS；未知方法用例由 hover
改 completion（仍 -32601）。make test 全绿（659 PASS、
0 FAIL），make selfhost A==B 292/0 逐字节一致，改动的
selfhost/lsp.mou 经 moufmt -w 后 --check 干净。

输项如实：无 completion/references/rename；字段/方法/
模块函数（x.len、map.get、str.find）hover/definition 为
null，不给 builtin 签名；无标注 let/mut 与 for 变量不显示
推断类型，ensures 里的 result 不解析；import 声明按磁盘
文本解析（已打开的 import 文档未保存改动不反映，与诊断
同口径），loader 失败（任一 import 坏）时跨文件解析回
null；每次 hover/definition 重 lex+parse 主文档、跨文件
时重跑 loader，无缓存；单线程与 600s CPU 会话上限不变。
下一步评估：摩擦项（Result.or、str.rfind、read_chunk
非阻塞形）、git 依赖（先场景证明）、completion，或
major 增量化。

## v1.11.0（2026-12-29 每日进化）：LSP completion + references

决议：执行 v1.10 节留的输项（无 completion/references/
rename）中的 completion 与 references，rename 继续留作
输项。场景：编辑器/agent 在 .mou 文件里打字时补全标识符
与模块成员，并查一个符号在当前文件内的全部使用处。验收
标准先行钉死：initialize capabilities 新增
completionProvider（triggerCharacters ["."]）与
referencesProvider；completion 在标识符位置返回 label/
kind/detail 候选，来源为光标处作用域内局部（参数/let/
mut/for，遮蔽正确、声明后才可见）、同文件顶层 fn/struct/
program、import（含传递）顶层 fn/struct、关键字、内置
类型名、stdlib 模块名，服务端按当前词前缀过滤、同名
去重（内层遮蔽外层只留内层）；光标紧跟「模块名.」或
「模块名.部分前缀」时只返回该模块成员，成员表与 sema
实际接受的一致；字符串/注释内、数字后、未打开文档
返回空数组 []（钉死为空数组不是 null），不崩不杀
server；打字中文档常语法无效（刚敲完 str.、半截标识符
在文件尾），completion 必须在这种状态下仍工作。
references 返回符号在当前文档内的全部使用处，
includeDeclaration 控制是否含声明处，判定同一符号走与
hover/definition 相同的解析（同名不同作用域不误报，
字段/方法/字符串/注释不算），未知/非标识符/未打开/
语法无效返回 []。权限面不扩（import 只走既有
io.read_dir("/")）、语言面/语义/诊断/CLI 逐字节不变、
bootstrap 不动。

实现：selfhost/lsp.mou 新增 ls_completion 与
ls_references。completion 先做源码层判定：光标在字符串/
注释内（源码扫描，f-string 插值按字符串计）、前缀以
数字开头、空前缀且前一字符不是可起标识符的位置，一律
[]；前缀为光标前连续标识符字节。点号上下文：record
update 的 ..base 按普通标识符；其余「段.」只有段是
stdlib 模块名（以 sema sm_is_module 的 16 个为准）才
补成员，字段/方法补全不提供、回 []；局部变量遮蔽模块
名时（语法有效时查作用域）同样回 []。成员表
ls_module_members 从 sema.mou sm_check_module_call 分发
表逐项提取（16 模块 122 成员，脚本核对与分发表逐模块
完全一致），detail 为「模块.成员」，不编造签名。一般
候选在语法有效时组装：局部复用 v1.10 ls_env_walk 作用
域行走（同一套遮蔽/可见性逻辑，不另写），内层优先；
同文件顶层与 import 顶层（loader 合并声明表，传递
import 自然覆盖，逐文件读一次）detail 为声明原文压成
一行（fn 签名头、struct/program 原文、局部类型标注，
无标注不编造推断类型）；再加模块名（detail "stdlib
module"）、内置构造器 ok/some/none/unit、内置类型名
（与 sema sm_resolve_type 的池一致）、关键字（与 lexer
lx_keyword 一致）。按优先级加入并按 label 去重、按前缀
过滤。退化策略：lex/parse 失败时退到 token 扫描——
fn/struct/program 关键字后的顶层声明名 + 模块/内置/
关键字，模块成员照常（成员表与文档无关）；局部与
import 候选需要 parse，退化时缺席。references 先用
ls_resolve 定目标声明，再扫当前文档同名标识符 token，
逐个用同一套 ls_classify + ls_env_walk + 顶层查找重新
解析，与目标声明同 (uri,line,character) 才算同一符号；
声明处本身仅 includeDeclaration=true 时计入，import
符号的声明在别的文件，includeDeclaration=true 时含
该跨文件声明 Location 并排首位（口径在此钉死）。未知
方法测试用例由 completion 改 rename（仍 -32601）。

证据：tests/run_lsp.py 新增 25 项（capabilities 声明；
标识符补全的局部前缀/作用域内外/遮蔽去重/顶层与
import 与传递 import/关键字与模块名与内置类型在场；
模块成员 str. 语法无效状态全表、str.fi 前缀、list.pu、
局部遮蔽模块名、字段位置空数组；字符串/注释/未打开
空数组；半截标识符退化补顶层名；references 的 fn 多处
使用/从使用处查/includeDeclaration 真假、局部遮蔽内
外不串、import 符号使用处与跨文件声明、struct 多处、
字段名/未知/未打开/字符串内空数组），LSP 套件 78
PASS。make test 全绿（684 PASS、0 FAIL），make
selfhost A==B 292/0 逐字节一致，改动的 selfhost/lsp.mou
经 moufmt -w 后 --check 干净。

输项如实：无 rename；references 只查当前文档（无
workspace 索引，别的打开文档与 import 文件里的使用处
不查）；completion 无字段/方法补全（x. 与非模块段. 回
[]）、无推断类型（detail 只给写明的标注）、f-string
插值内按字符串回 []、退化（语法无效）时无局部与
import 候选、声明名位置与类型位置不做上下文收窄
（候选全集按前缀过滤）；每次请求重 lex+parse、跨文件
时重跑 loader，无缓存；单线程与 600s CPU 会话上限
不变。下一步评估：摩擦项（Result.or、str.rfind、
read_chunk 非阻塞形）、git 依赖（先场景证明）、rename，
或 major 增量化。

## v1.12.0（2026-12-30 每日进化）：LSP rename

决议：执行 v1.11 节留的输项（无 rename）。场景：编辑器/
agent 在 .mou 文件里把光标放在符号上改名，全部使用处
一起改。验收标准先行钉死：initialize capabilities 新增
renameProvider {prepareProvider: true}；prepareRename 在
可重命名符号（同文件声明的 fn/struct/program、局部
let/mut/param/for 变量，含从使用处触发）上返回
{range, placeholder}（光标 token 的 range 与当前名，此
形式钉死）；不可重命名位置返回 null——字段/方法名、
字符串/注释内、关键字、未知符号、未打开文档、语法无效
文档、以及声明在 import 文件中的符号（只改当前文档会
与声明脱节，跨文件 rename 不做）；rename 校验 newName
为合法标识符（与 lexer 规则一致：首字符字母/下划线、
后续字母数字下划线，ASCII 口径）且非关键字，非法回
JSON-RPC error -32602 不产生 edit；合法时返回
WorkspaceEdit {changes: {<uri>: [TextEdit...]}}，edits
覆盖当前文档内该符号全部出现处（声明+全部使用，判定
同一符号走与 references 相同解析，遮蔽不串），每个
edit 精确覆盖标识符；不可重命名位置 rename 回 null
（与 prepareRename 一致）；应用 edits 后文档仍能 parse
（测试实际应用验证）。权限面不扩（import 只走既有
io.read_dir("/")）、语言面/语义/诊断/CLI 逐字节不变、
bootstrap 不动。

实现：selfhost/lsp.mou 把 references 的出现处扫描抽成
ls_occurrences（当前文档内同名 token 逐个用同一套
ls_classify + ls_env_walk + 顶层查找重新解析），
references 与 rename 共用，判定同一符号字面同路。
prepareRename/rename 先用 ls_resolve 定目标声明，声明
uri 不是当前文档（import 符号）即 null。候选 token 从
纯标识符扩到可作声明名的上下文关键字（caps/budget/
effects/require/ensure，与 ls_resolve 的 token 口径
一致）：classify 本就把它们的关键字用法（program 的
budget/caps 段、effects 列表、require/ensure 语句）判
null，所以 main 的 caps 参数可正常 rename（program 的
caps 段不误改），references 顺带修好同类名字此前回
空数组的缺口。LDecl 新增 nkind（声明节点 kind），
rename 据此校验 struct 新名须大写开头（parser 硬
要求，改小写必然 parse 失败），与标识符/关键字校验
一起回 -32602 并说明原因；校验顺序钉死为先判可重
命名性（不可重命名回 null 优先于 newName 非法）。
f-string 插值与 record update 的 ..base 都是真标识符
token，出现处自然覆盖。未知方法测试用例由 rename 改
textDocument/documentHighlight（仍 -32601）。

证据：tests/run_lsp.py 新增 21 项（renameProvider
capability；prepareRename 的 fn 声明/使用处/局部
{range, placeholder} 精确；rename fn 全部出现处 edits
精确且不含同名局部、应用 edits 后打开零诊断；局部
遮蔽内外不串；struct 全部出现处；struct 小写新名、
非法 newName、关键字（含上下文关键字 caps）newName
均 -32602；字段/字符串/注释/关键字/未知、未打开、
import 符号、语法无效文档 prepare/rename 均 null；
caps 参数 rename 不误改 program caps 段且 references
同名可查；program/param（含契约头使用处）/for 变量
rename；无冲突检测行为钉死），LSP 套件 99 PASS。
make test 全绿（705 PASS、0 FAIL），make
selfhost A==B 292/0 逐字节一致，改动的
selfhost/lsp.mou 经 mouc fmt -w 后 --check 干净
（selfhost/*.mou 全仓 --check 亦干净）。

输项如实：rename 只当前文档（无 workspace 索引，别的
打开文档与 import 文件里的使用处不改）；import 符号
不可 rename（prepare/rename 回 null，跨文件 rename
不做）；无语义冲突检测——newName 与同作用域已有声明
同名时 edit 照常返回，可能产生重复声明（E_SEMA_008）
或遮蔽捕获，测试钉死此行为，客户端/用户自负；字段/
方法名不可 rename；每次请求重 lex+parse、跨文件判定
时重跑 loader，无缓存；单线程与 600s CPU 会话上限
不变。下一步评估：摩擦项（Result.or、str.rfind、
read_chunk 非阻塞形）、git 依赖（先场景证明），或
major 增量化。

## v1.13.0（2026-12-31 每日进化）：git 依赖

决议：执行包管理下一步——v1.7 路径依赖之后补 git 依赖，
场景先行证明：本地 git 库作依赖、mou.json 写
{"git": "file://...", "rev": "<commit>"}，v1.12 的 vendor
以 E_VENDOR_001「has no path」拒绝，即跨仓库复用库只能
手工克隆再指 path，pin 与来源不进锁。验收标准先行钉死：
manifest 两种来源恰选其一（path / git），可选 subdir 选
源内子目录；git URL 只许 https:// 与 file:///，拒 userinfo
（凭证不进 manifest 与锁）、拒 ssh/ext::/git:// 等传输，
全部在 git 运行前 E_VENDOR_001；rev 必须是完整 40 位
commit 哈希，分支/标签拒绝（会移动，pin 不成立）；同步
克隆到 vendor/.git-tmp-<name>、detached checkout、核对
HEAD 等于 pin、按路径依赖同规则拷贝进 vendor/<name>/
（非 .mou 与 .git/ 内文件不拷、符号链接 .mou 拒绝）、
删临时克隆；锁 source 记 git+<url>#<rev>，有 subdir 另记
字段，--check 比对 source 与 subdir 且不需要源码在场、
不需要 git；git 以中和配置运行（GIT_CONFIG_GLOBAL/SYSTEM
=/dev/null 无 insteadOf 重写与凭证助手、core.hooksPath
=/dev/null、protocol 只许 https/file、GIT_TERMINAL_PROMPT
=0），manifest 不能重定向抓取或借 git 执行代码；失败
留下的临时克隆下次运行先清理，被换成符号链接则拒绝
删除（E_VENDOR_002），永不跟随链接删项目外文件。
语言面/语义/诊断/CLI 逐字节不变、bootstrap 不动；mouc
程序新增 git: proc.allow("git") 能力，只有 vendor 命令
运行它——这是编译器自身权限面的一次显式扩张，记在此处。

实现：selfhost/vendor.mou 的 VDDeps 扩为 kinds/sources/
urls/revs/subdirs 平行表，manifest 解析做全部校验；
vd_git_fetch 克隆+checkout+rev-parse 核对，vd_remove_tree
带 realpath 守卫删临时克隆（walk 不跟随链接，克隆内链接
只 unlink 不下降）；vd_collect 跳过 .git/ 组件（克隆与
本身是 checkout 的 path 依赖同口径）；vd_sync 按 kind 分发
来源、拷贝后删临时克隆，vd_check 比对 canonical source
与 subdir。路径依赖锁格式不变（无 subdir 时字节同旧）。

证据：tests/run_vendor.sh 新增 22 项（file:// 离线仓两
commit：pin 旧 commit 得旧内容、check 察觉 re-pin 未同步、
re-pin 后内容跟随、subdir 只拷子目录、锁 source 精确、
删仓后 --check 仍过；ext::/userinfo/分支名/无 rev/
path+git 同现/subdir ../ 均 E_VENDOR_001；仓库不存在/
不存在的 rev 为 E_VENDOR_002 且下次运行恢复、临时路径
植入符号链接被拒且链接目标完好、仓内符号链接 .mou 被
拒），vendor 套件 41 PASS。make test 全绿（727 PASS、
0 FAIL），make selfhost A==B 292/0 逐字节一致，改动的
selfhost 文件经 mouc fmt -w 后 --check 干净。当天真用
本地 version_scan.mou 扫 7 文件版本号一致性（更新其
硬编码版本对后重跑，残留 1.12.0 均为历史条目），脚本留
~/workspace/moulang-apps/ 未进仓库，无新摩擦。

输项如实：全量克隆（无 shallow/partial clone，换取任意
可达 rev 都能 checkout；大仓慢）；只 https/file，私有仓
的 https 凭证助手被中和配置一并关掉、userinfo 又被拒，
私有 git 依赖暂不可用；无版本解析/注册中心/传递依赖，
升级靠手改 rev 后看锁 diff；克隆失败或拷贝中途致命退出
会留临时克隆到下次运行清理；git 不在 PATH 时 git 依赖
报 E_VENDOR_002（path 依赖与 --check 不受影响）。下一步
评估：摩擦项（Result.or、str.rfind、read_chunk 非阻塞
形），或 major 增量化。

## v1.14.0（2027-01-01 每日进化）：LSP 跨文件 references + rename

决议：执行 v1.12 节留的输项（rename 只当前文档、无
workspace 索引、import 符号不可 rename）。场景：agent/编辑器
在多文件项目里（main.mou import "lib.mou"，或 lib 被多个
文件 import）对顶层 fn/struct/program 做 references 应列出
工作区内全部使用处，rename 应一次改掉声明与所有文件里的
使用处，改名不漏。验收标准先行钉死：工作区根取
initialize 的 rootUri（或 workspaceFolders[0].uri，无则
rootPath；根不存在/不是目录按无根处理），无根时退回
v1.12 行为（只当前文档、import 符号不可 rename）不报错；
扫描根下递归 .mou 文件并逐个 lex+parse（cap 模式同现有），
有界且界限记明（见下），跳过 vendor/ 与隐藏目录、不跟随
符号链接目录，语法坏的文件跳过不崩；顶层符号以「声明
文件 + 名字」为身份，references 返回声明文件与所有
import 它（含传递 import）的文件中的使用处，
includeDeclaration 控制声明处（声明不在当前文档时排
首位，同 v1.11 口径），遮蔽规则与单文件解析一致（同名
局部遮蔽顶层不算，自己声明同名顶层符号的文件、未
import 声明文件却用同名未知符号的文件都不算）；打开的
未保存文档版本优先于磁盘版（含尚未落盘的打开文档、
声明文件未保存时声明位置按打开文本重定，名字已不在
声明文件打开文本中则回 []/null 不拿旧位置硬改）；rename
对顶层符号（含从使用处触发、含声明在 import 文件中）
返回 WorkspaceEdit，changes 按 uri 分组覆盖全部文件，
newName 校验同 v1.12（合法标识符、非关键字、struct 大写
开头，非法 -32602 无 edit，先判可重命名性），
prepareRename 对跨文件顶层符号返回 range+placeholder
不再 null；局部符号（let/mut/param/for）行为不变、只当前
文档；字段/方法/字符串/注释/未知/语法无效仍 null/[]。
权限面不扩：扫描只走 mouc 已有 io.read_dir("/") 读路径
（list_dir/stat/stat_size/realpath/read 逐调用 containment
复查不变），不新增能力；语言面/语义/诊断/CLI 逐字节
不变，bootstrap 不动。

实现：selfhost/lsp.mou 的 LSt 新增 root（initialize 时按
上序解析并验目录）；出现处扫描从 ls_occurrences 泛化为
ls_occurrences_in（单文件版，参数带声明文件路径与该文件
未解析使用处实际解析到的 provider 文件），references 与
rename 共用。工作区扫描 ls_scan_dir 用 list_dir 递归
（不用 walk：要剪枝 vendor/隐藏、要部分结果、要逐文件
上限）：上限为扫描文件至多 512 个、单文件至多 1 MiB、
扫描磁盘文本合计至多 16 MiB、目录深度至多 16、 检查的目录条目
至多 20000；vendor/ 与点开头条目跳过，符号链接
目录与文件以 realpath 与期望路径比对识别并跳过（根
本身可为符号链接）；打开文档与声明文件即使在根外或超
界也始终纳入。每个文件 lex+parse 一次（cap=1），import
边由顶层 import 节点按 loader 形式校验后相对导入文件
目录规范化。使用处判定：先 classify + 作用域行走（局部
遮蔽先行），再同文件顶层，最后 provider——
ls_ws_provider 沿 import 图做 loader 序 DFS（直接 import
按序、各自的 import 紧随，访问集防环），且 import 目标
必须落在用符号文件的目录树内（同 loader 的 main 树
约束口径）；provider 不是声明文件的使用处不计。目标
声明位置从扫描到的声明文件（打开文本优先）按名字+节点
kind 重定。结果按文件路径排序、文件内文档序，rename 的
changes 同序分组。无根/局部走 ls_current_occs，判定与
v1.12 逐字同路（未解析使用处假设解析到 import 目标的
旧口径只在该路径保留）。

证据：tests/run_lsp.py 新增 22 项（专用工作区
lib+main+other+chain/trans 传递 import 三文件以上场景：
fn/struct references 全部 importer 精确分组、
includeDeclaration 声明首位、prepareRename 从 importer
触发、rename fn/struct 全部文件 edits 精确分组、应用
edits 到全部文件后打开零诊断且遮蔽局部/字符串/注释
旧名保留、非法/关键字/struct 小写新名 -32602、局部只
当前文档、字段/未知 null、未保存文档多一处使用计入、
未落盘打开文档计入、声明文件未保存移位后声明位置与
rename edits 跟随打开文本、无根退回当前文档且 import
符号 rename null、workspaceFolders 与 rootPath 两种根；
vendor/、.hidden/、符号链接目录 loop、符号链接文件、
同名自声明文件、未知同名文件、语法坏 importer 均在
场景内且不计入），并更新 v1.11/v1.12 两项旧期望
（import 符号 references 计入另一 importer、rename
跨四文件）。LSP 套件 121 PASS。make test 全绿
（749 PASS、0 FAIL），make selfhost A==B 292/0 逐字节
一致，改动的 selfhost/lsp.mou 经 mouc fmt --check 干净。
另实测以本仓库为根（144 个 .mou）references 约 1.2 秒
返回（每次请求重扫描、无缓存）。

输项如实：扫描有界，超界文件（>512 个、单文件 >1 MiB、
合计 >16 MiB、深度 >16）静默不纳入，references/rename
可能漏改（打开文档与声明文件除外）；vendor/ 与隐藏
目录内的使用处不查（声明文件在其中时其内部出现处
查、其它 vendor 文件不查）；符号链接拼写不统一（经
链接 import 声明文件的使用处、链接文件本身不计）；
只认第一个 workspace folder，initialize 后根变化
（didChangeWorkspaceFolders）不跟随；不 import 声明
文件的使用处不计，即使扁平合并后在同一程序里能解析
（如 lib 用 main 里定义的符号）；import 中间文件语法
坏或超界时传递边断开；无语义冲突检测不变（改到同
作用域已有名照常返回 edits）；每次 references/rename/
prepareRename（跨文件时）重扫描重 parse 整个工作区，
无缓存；hover/definition/completion 口径不变（import
声明仍按磁盘文本）。下一步评估：摩擦项（Result.or、
str.rfind、read_chunk 非阻塞形），或 major 增量化。

## v1.15.0（2027-01-02 每日进化）：摩擦清仓

决议：清掉记了多日的四处摩擦（出处：v1.9 节真用记录三处
——Result 无 or、 无 str.rfind、模块函数误写 fix_hint 整段
倒目录；加上同节 LSP 撞到的 read_chunk 精确填充）。四项
语义先行钉死：① result.or(r, fallback)→T，Ok 取值、Err
取 fallback，fallback 总是求值（与 option.or 对称），
fallback 类型须与 Ok 一致，第一参非 Result 报 E_SEMA_002、
参数个数不对 E_SEMA_003；is_ok/error/or 三入口分工
（分支/取 Err/容错默认值），SPEC 原「一种操作一个入口」
表述随之修正。② str.rfind(haystack, needle, start)→Int
字节偏移，返回 >= start 的最后一次出现、无则 -1，start
clamp [0, len]，空 needle 返回 len，needle 过长 -1。
③ Reader.read_some(max)→Result<Option<Str>, Err> 不精确
填充：至多一次底层 read()，管道有多少返回多少；内部已有
缓冲字节时直接返回至多 max 的缓冲内容、不做 syscall；
EOF none()，max<=0 报 E_IO_002，clamp 64MiB，借用寿命、
与 next_lines 混用 E_IO_002、effect charge io.read 均同
read_chunk；read_chunk 精确填充语义不变，SPEC 把原「至多
max 字节」的含糊表述改准。④ 未知模块成员诊断收窄：模块
名已知时 fix_hint 只列该模块成员（形如 "str: find/rfind/
..."）、candidates 只从该模块成员挑，模块名未知保持现状；
诊断 code/其它字段不变。权限模型不削弱，bootstrap 不动，
因此 selfhost 源码自身不使用新 API。

实现：runtime 新增 mou_result_or（镜像 mou_option_or）、
mou_str_rfind（镜像 mou_str_find，预算检查点同为每 4096
候选）、mou_cap_reader_read_some（缓冲优先、单次 read、
EINTR 重试，复用 h->line 借用视图与 read_mode 规则，混用
错误文案三处同步加 read_some），及三个 asm 包装
mou_asm_result_or / mou_asm_str_rfind /
mou_asm_cap_reader_read_some。sema：result 块扩 or 分支
镜像 option.or 类型规则；str.find 分发并入 rfind；Reader
方法表加 read_some（Int 参、io.read effect、返回
Result<Option<Str>>）；新增 sm_module_members 成员表
（与 lsp.mou completion 表逐项一致，脚本核对 16 模块集合
相等），未知成员诊断改用该表生成 fix_hint 与 candidates，
删原全目录字符串与跨模块成员池。codegen_c：result.or
镜像 option.or 的装箱 fallback + unbox 特殊形，Reader
helper_args 名单加 read_some；codegen_asm：模块调用本就
泛型 mou_asm_<mod>_<m>，只 helper_args 名单加 read_some。
lsp completion 成员表加 result.or、str.rfind，版本号
1.15.0 同步 Makefile/lsp/run_lsp.py。SPEC_FOR_AI、AGENTS
成员目录同步三新入口与 read_chunk 精确填充表述。

证据：tests/m21_friction.mou 自检（result.or Ok/Err 两路、
Str/List 型、fallback 总是求值以 ? 传播证明、与 ? 混用；
rfind 多出现取最后、start 命中/越过/负数 clamp、空
needle、needle 过长、无命中、重叠、空 haystack、中文多
字节按字节偏移；read_some 普通文件至多 max 后排空、EOF
none 重复、max<=0 E_IO_002、next_line 后缓冲续读、与
next_lines 双向混用 E_IO_002、管道写端写 5 字节不关时
立即返回）双后端跑，tests/run_m21.sh 另含 read_chunk 同
管道场景阻塞的 timeout 对照（双后端）与诊断检查
（str.get fix_hint 只含 str 成员且含 rfind、candidates
只含 str 成员、str.fnd 候选含 find、result.orr 的
fix_hint 恰为 "result: is_ok/error/or"、foo.bar 仍含全
模块名目录、result.or arity E_SEMA_003 与非 Result
E_SEMA_002），共 7 PASS；tests/err_result_or_type.mou
负例（fallback 类型错 E_SEMA_002）进 Makefile check_err；
LSP 新增 result 成员补全 1 项、str 成员表期望加 rfind，
LSP 套件 122 PASS。make test 全绿（768 PASS、0 FAIL），
make selfhost A==B 301/0 逐字节一致，改动的 .mou 经
mouc fmt --check 干净。

输项如实：LSP header 仍逐字节读——read_some 已备好，但
selfhost 源码不能用它（bootstrap 种子编译不了新 API，
既定政策不双写 C 版），等种子更新再迁；同理 result.or/
str.rfind 暂不能用于 selfhost 自身。裸 err()/none() 无
上下文时 or 的返回类型未知，C 后端生成代码会编译失败
（option.or 既有同病，本轮测试撞到后确认非新引入；
带类型标注/helper 返回绕开），推断补全未做。read_some
缓冲优先意味着 next_line 后一次调用可能只返回缓冲残余
而非 max，调用方须循环；单次 read 返回量依 OS 与管道
状态，不保证填满（语义本身如此）。rfind 从末尾逐字节
memcmp，无 find 的 memchr 式跳跃，大 haystack 加长
needle 最坏 O(n·m)（预算检查点在）。未知模块名仍走
E_SEMA_001 全模块名目录（现状，未动）。下一步评估：
major 增量化，或 bootstrap 种子更新后把 LSP header 迁
read_some 并在 selfhost 内用上 result.or/str.rfind。
