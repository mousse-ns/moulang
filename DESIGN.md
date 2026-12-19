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
- M3：预算强制 + 契约运行时检查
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
