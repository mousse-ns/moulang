# Moulang 规范（给 agent）v0.2 / M1

写 `.mou` 程序前读完本文件。每条规则正反例成对。编译器：`./mouc file.mou`，
成功输出 AST 并以 0 退出；失败在 stderr 输出单行 JSON 诊断（语义错误最多收集 20 个），以 1 退出。
警告（`level:"warning"`）不导致失败，但应修复。

## 程序结构

顶层只有三种声明：`program`（至多一个）、`fn`、`struct`。无嵌套定义、无类、无全局变量。

```mou
program price_watch {
  budget { cpu_ms: 5000, mem_mb: 64, net_bytes: 1048576 }
  caps { net: net.allow("api.example.com"), out: io.write("report.md") }
}
```

- `budget` 字段只有 `cpu_ms` / `mem_mb` / `net_bytes`，值必须是整数字面量。
- `caps` 声明能力，值只能是能力构造器且作用域是字符串字面量：
  `net.allow("host")`→`Net`、`io.write("path")`→`IoWrite`、`io.read("path")`→`IoRead`、
  `clock.system()`→`Clock`、`rand.system()`→`Rand`、`proc.allow("cmd")`→`Proc`。
- 反例：`caps { x: open("f") }`（E_SEMA_013）；`budget { time: 5 }`（E_SEMA_013）。

## 函数与效应

```mou
fn fetch_price(net: Net, sku: Str) -> Result<Int, Err> effects [net @limit=10]
  requires sku.len > 0
  ensures result == ok(0) || true
{
  require sku.len > 0
  let resp = net.get("https://api.example.com/price/" + sku)?
  return ok(json.int(resp.body, "price_cents")?)
}
```

- 参数必须标注类型；省略 `-> Type` 表示返回 `Unit`；省略 `effects` 表示无效应（pure）。
- 效应只有：`pure`、`io.read`、`io.write`、`net`、`clock`、`rand`、`proc`。
  `pure` 不能与其它效应同列。效应可带 `@limit=N` 预算。
- **效应覆盖**：调用方效应集必须覆盖被调用方；直接用能力方法也一样
  （`Net.get` 需 `net`，`IoWrite.write` 需 `io.write`，`IoRead.read` 需 `io.read`，
  `Clock.now` 需 `clock`，`Rand.int` 需 `rand`）。违反报 E_SEMA_004 并给出传播链。
- 反例：`effects []` 的函数调用 `effects [net]` 的函数（E_SEMA_004）。
- 无重载、无默认参数；参数个数必须精确匹配（E_SEMA_003）。

## 契约

- 签名区：`requires <Bool>` / `ensures <Bool>` 写在返回类型与 effects 之后、函数体之前，可多条。
  `ensures` 里可用 `result` 指代返回值。
- 体内兼容写法：`require <Bool>` / `ensure <Bool>` 作为语句。
- 契约必须是 `Bool`，否则 E_SEMA_011。反例：`requires x`（x 是 Int）。
- 有效应但无任何契约的函数触发警告 W_LINT_001。给它加至少一条契约。

## 类型

基础：`Int` `Float` `Bool` `Str` `Bytes` `Unit`。复合：`List<T>`、`Map<Str, T>`（键只能 Str）、
`Option<T>`、`Result<T, E>`、用户 `struct`、能力类型 `Net/IoRead/IoWrite/Clock/Rand/Proc`、
`Caps`（caps 集合，须先在 program 块声明 caps）、`Err`、`Response`（`.body: Str`、`.status: Int`）。

**无隐式转换。** 正例 `"price=" + price.str`；反例 `"price=" + price`（E_SEMA_002）。
`.str` 可用于 Int/Float/Bool。`.len` 可用于 Str/Bytes/List/Map，返回 Int。

结构体：

```mou
struct Point { x: Int, y: Int }
fn f(p: Point) -> Int { return p.x }
fn g() -> Point { return Point { x: 1, y: 2 } }
```

字面量必须给全所有字段、无重复、无未知字段（E_SEMA_006/008）。字段不可赋值。

## 变量与语句

```mou
let x = 1          // 不可变，类型推断
let y: Int = 2     // 标注须与初值一致
mut total: Int = 0
total = total + 1  // 只有 mut 可赋值
```

- 给 `let` 变量或参数赋值报 E_SEMA_007。字段/索引赋值不支持（E_SEMA_007）。
- `if <Bool> { } else { }`、`while <Bool> { }`：条件必须是 Bool，无真值性（E_SEMA_011）。
- `return <expr>` 类型必须与签名一致（E_SEMA_002）；非 Unit 函数必须有 return（E_SEMA_012）。
- 语句间分号可选。注释 `//`。

## 表达式

- 字面量：整数、浮点、`"字符串"`（转义 `\n \t \r \" \\ \0`）、`true`、`false`、`unit`、
  列表 `[1, 2, 3]`（元素同型，E_SEMA_002）。
- 运算：`+ - * / %`（% 仅 Int）、比较 `< <= > >=`（同型数字或两 Str）、
  `== !=`（同型）、`&& ||`（Bool）、一元 `-`（数字）、`!`（Bool）。
  `Str + Str` 是拼接；`Int + Float` 是错误（E_SEMA_002），先显式转换（M1 暂无转换函数，改字面量类型）。
- 索引：`list[i: Int]`、`map[k: Str]`。`list.get(i)`→`Option<T>`，`map.get(k)`→`Option<T>`。
- 构造器：`ok(v)`→`Result<T, Err>`、`err(e)`→`Result<_, E>`、`some(v)`→`Option<T>`、`none()`→`Option<_>`。
- `expr?` 只用于 `Result<T, E>`，得到 `T`；所在函数必须返回 `Result<_, E>` 且错误类型一致（E_SEMA_010/002）。
- 内置模块（一种操作一个入口）：`json.int(body, key)` / `json.str` / `json.float` / `json.bool`
  均返回 `Result<T, Err>`；`map.empty()`→`Map<Str, T>`（由标注推断）。
- 能力方法：`net.get(url: Str)`→`Result<Response, Err>`；
  `out.write(s: Str)`→`Result<Unit, Err>`；`inp.read()`→`Result<Str, Err>`；
  `clock.now()`→`Int`；`rand.int(max: Int)`→`Int`。
- `caps.<name>` 引用已声明能力；未声明报 E_SEMA_006 并给候选名。
- 未定义名字报 E_SEMA_001 并给 `candidates` 近似名——优先按候选修正拼写。
- 函数不是值，不能把函数名当变量用（E_SEMA_010）。

## 完整示例

见 `examples/price_watch.mou`。注意其中 `main` 无契约会触发 W_LINT_001 警告（不失败）。

## 诊断格式

```json
{"code":"E_SEMA_004","level":"error","line":11,"col":19,"message":"...","expected":"net","fix_hint":"...","candidates":[],"chain":"main -> fetch (missing effect net)","retry":false}
```

按 `code` 修，不要解析 message 散文。`candidates` 是名字修正候选；`chain` 是效应传播链。

## 错误码表

| 码 | 含义 |
|---|---|
| E_LEX_001 | 非法字符 |
| E_LEX_002 | 字符串未闭合 |
| E_LEX_003 | 未知转义 |
| E_PARSE_001 | 期望某 token |
| E_PARSE_002 | 块未闭合 |
| E_PARSE_003 | program 块内容非法 |
| E_PARSE_004 | 效应标注非法（只支持 @limit=N） |
| E_PARSE_005 | 期望表达式 |
| E_PARSE_006 | 顶层非法声明 |
| E_IO_001 | 文件不可读 |
| E_SEMA_001 | 未定义名字（带 candidates） |
| E_SEMA_002 | 类型不匹配（含运算/比较/返回/实参） |
| E_SEMA_003 | 参数个数不匹配 |
| E_SEMA_004 | 效应未覆盖（带 chain） |
| E_SEMA_005 | 未知类型 / 类型参数个数错误 / 未知结构体 |
| E_SEMA_006 | 未知字段 / 能力 / 成员 / 方法 |
| E_SEMA_007 | 给不可变变量赋值 / 非法赋值目标 |
| E_SEMA_008 | 重复定义（函数/结构体/字段/参数/能力/program） |
| E_SEMA_009 | 未知效应 / pure 与其它效应同列 |
| E_SEMA_010 | 非法操作（? 非 Result、调用非函数、索引非容器等） |
| E_SEMA_011 | 条件或契约不是 Bool |
| E_SEMA_012 | 非 Unit 函数无 return |
| E_SEMA_013 | budget/caps 声明非法 |
| W_LINT_001 | 有效应但无契约（警告） |

## M1 边界（还没做）

无代码生成（M2）；契约只查类型不证明/不运行时检查（M3）；预算只查声明不强制（M3）；
无 Int↔Float 转换函数；`err(e)` 的成功类型靠上下文匹配；同作用域 let 重声明暂未拦截（遮蔽合法）。
