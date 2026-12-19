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
  let price = fetch_price(caps.net, "ssd-1tb")?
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

## 编译器架构（C 写）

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
- 编译器本体：C11，单文件起步（目标 < 5000 行），无第三方依赖。
- 运行时：C 写，能力表在启动时由 program 块的 caps 声明构建，越界访问在运行时二次拦截（纵深防御）。

## 里程碑

- M0：lexer + parser + AST 打印，能解析上面的示例
- M1：语义检查（类型/效应/能力）+ JSON 诊断
- M2：生成 C 后端 + 运行时，示例程序真跑通（抓价写文件）
- M3：预算强制 + 契约运行时检查（已完成 2026-12-20，见文末 M3 决议）
- M4：x86-64 汇编后端，摆脱 cc 依赖
- M5：用它重写一个真实日常任务（如 SSD 行情抓取），验收可用性

## 待定

- 名字（Moulang / 其他）
- 目标平台只 Linux x86-64，还是预留 ARM64
- 标准库范围：JSON、HTTP 客户端是否进 v0
- 许可证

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
- **M4 x86-64 汇编后端**：直出汇编、调 as/ld（或自带 ELF 写出），摆脱 cc 依赖；
  生成 C 后端保留为对照。验收：同一批示例两后端行为一致，汇编版不依赖 cc 构建。
- **M5 真实任务验收**：用 Moulang 重写 SSD 行情抓取（现 cron 任务的抓取部分）并实际跑一周；
  模块系统设计定稿。验收：真实产出与现流程一致，摩擦点回流语言设计。
- **M6 自举**：用 Moulang 重写编译器（lexer/parser/sema/codegen 按模块拆分），
  按上文 A/B 标准验收；C 版退役为 bootstrap 存档。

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
