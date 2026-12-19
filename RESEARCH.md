# 调研记录（2026-12-20）

对象：AILANG、Edict、Codong、Axis、Intent、MoonBit、SafeLisp（此前已读）、Anthropic Rattle（读仓库 README/AGENTS.md 原文，未构建）。
目录背景：agentlanguages.dev 截至 2026-12-19 收录 74 门，分语法/验证/编排三派。

## 逐个提炼

### AILANG（验证+编排，最接近我们的定位）
- 效应进签名 `func f() -> T ! {IO, FS}`，运行时 `--caps IO,FS` 显式授予，deny-by-default；`pure func` 与非空效应行组合是类型错误。
- 效应可带预算 `@limit=N`，调用方按被调用方声明的预算扣费（semantic charging），超限结构化失败。→ 我们的 budget 只有程序级，可加效应级次数预算。
- 契约 `requires`/`ensures` 用 Z3 证，证不了给反例；诊断 `check --format=agent` 结构化输出；执行产出 JSONL trace 可回放审计。
- 坑：功能面铺得极大（IFC 污点标签、AI 效应、双引擎、WASM），pre-1.0 仍在变；纯函数式（无循环靠递归）对胶水脚本不友好。我们取效应/能力/预算/诊断，砍其余。

### Edict（语法派极端）
- 无文本语法，程序就是 JSON AST，经 MCP 提交；管线每阶段失败都回结构化错误并附修复材料：名字解析给候选、类型给期望类型、效应给传播链、契约给反例。
- 效应粗粒度五档 `pure/reads/writes/io/fails`，宿主运行前可检视所需能力；编译到 WASM 沙箱。
- 坑：JSON AST 对人审极不友好，token 成本高，diff 没法看。我们保留文本语法，但**诊断字段学它**：expected / candidates / propagation_chain / counterexample 按错误类别附带。

### Codong（语法派，与我们口号几乎同文）
- 「AI 写、人审、机器执行」；一种操作一种写法延伸到标准库：九个内置模块零依赖、无包管理器，`http.get(url)` 唯一入口。
- 诊断 JSON 带 `fix` 和 `retry` 字段，紧凑格式自报省约 39% token；`?` 传播；附 SPEC_FOR_AI.md 整份规范注入 system prompt，正反例成对。
- 编译经 Go IR 再 `go build` 出原生二进制——和我们 v0 生成 C 调 cc 同思路，验证了这条路可行。
- 坑：2026-04 后停更；token 数字测的是编译器不是论点本身；无效应/能力系统，权限面是空的——正是我们要补的。

### Axis（语法派，小模型向）
- LL(1) 文法、前缀表达式、一个绑定一个操作，顶层只有 12 个构造；工具链导出文法状态机 JSON 和 per-state logit mask 做约束解码。
- 借鉴：文法保持 LL(1) 友好（递归下降无回溯）、顶层构造数量克制。坑：前缀表达式牺牲人读性，我们的作者是大模型+人审，不必。

### Intent（验证派）
- 契约强制：每函数 `requires`/`ensures`、循环 `invariant`/`decreases`；Z3 证可判定部分，其余变运行时检查——与我们「静态能证的证、证不了运行时查」完全同路，且已落地。
- 故意无类型推断，`let x: Int = 5` 全标注。坑：无证据表明模型能写对契约，契约在不等于契约对；项目小、停滞。我们取「契约是语法的一部分、可选东西会被 agent 跳过」这一条：M1 起 lint 对无契约的效应函数警告，但不强制（胶水脚本摩擦优先）。
- agent 文档三件套：AGENTS.md + 语言参考写成给 agent 的指令（「You are generating code in Intent」开头）。

### MoonBit（公司背书、真在发货的对照组）
- 顶层定义强制类型签名、结构式接口实现、代码平铺不嵌套，生成近乎线性、KV-cache 友好。→ 我们坚持顶层平铺、无类无嵌套定义。
- 工具链内建 agent + 语义采样；错误进签名（`raise`）但 try/catch 有误捕获取消信号的坑。→ 印证我们用 Result 不用异常。
- 坑：生态与训练数据是它的护城河，新语言学不来；只能靠规范文档注入补。

### Rattle（Anthropic，只借思想）
- 契约写在签名区：`requires { ... } ensures { ... }` 紧跟返回类型、函数体之前，人审一眼看到承诺。我们的 require/ensure 在函数体内，M1 考虑迁到签名区（M0 先兼容现示例）。
- AGENTS.md 做法：短、路由式——「写什么先读哪个 skill」一张表，不堆散文；skills 按 Agent Skills 格式分发。→ 我们仓库根放 AGENTS.md 路由表 + SPEC_FOR_AI.md 全规范（学 Codong 正反例）。
- 它自列的开放问题里有两条正是我们的主场：效应系统未统一（契约里各说各话）、资源界（栈/堆溢出无机制）。说明效应+预算进语言不是多余设计。
- 不借：依赖类型、证明义务、x86 模型。契约可读性它自己都承认是问题。

### C 写小型编译器（chibicc / clox 结构经验，不抄代码）
- chibicc 式：token 先全部 lex 成数组再 parse，错误定位靠 token 的 line/col；arena/一次性分配，编译器进程短命不逐个 free；诊断函数统一出口。
- clox 式：递归下降 + Pratt 表达式解析；panic mode 同步到语句边界恢复，一次报多个错。
- 我们的取舍：M0 先单错即停（诊断 JSON 一条，agent 修一个再来），M1 语义检查再做多错收集；AST 节点 arena 分配；字符串驻留（intern）留到 M1 符号表。

## 落到 DESIGN 的改动（已同步修订）
1. 诊断字段扩充：`expected` / `candidates` / `fix_hint` / `retry`，按类别附带（Edict+Codong）。
2. budget 增加效应级次数预算 `@limit` 语义（AILANG），程序级预算保留。
3. 仓库文档：AGENTS.md 路由表 + SPEC_FOR_AI.md 正反例规范（Rattle+Codong+Intent）。
4. 契约位置：M1 迁签名区，M0 解析体内写法（Rattle）。
5. 顶层平铺、无嵌套定义写成明文原则（MoonBit）；文法 LL(1) 友好写明（Axis）。
6. 标准库一种操作一个入口、零外部依赖进 v0 范围决议（Codong）：JSON+HTTP 进 v0。
