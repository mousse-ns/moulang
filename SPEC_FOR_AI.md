# Moulang 规范（给 agent）v1.0（自举达成：编译器本体是 Moulang 程序，见 selfhost/；C 版退役为 bootstrap/ 存档；里程碑与版本记录见 CHANGELOG.md，设计决议见 DESIGN.md）

写 `.mou` 程序前读完本文件。每条规则正反例成对。编译器两种模式：
`./mouc file.mou` 输出 AST；`./mouc build file.mou -o prog` 构建 ELF
（省略 `-o` 时输出 `build/<name>`）。两个后端，`--backend=c|asm` 选择
（`--asm` 是 `--backend=asm` 的简写），默认 `c`：
- `c`（对照后端，M8 起链预编译运行时）：生成 C（`build/<name>.c`），
  调用 cc 编译生成代码并链接预编译运行时对象 `runtime/mou_rt.o`
  （不再每次重编 `runtime/mou_rt.c`；对象由 `make runtime` 产出一次）。
  发布/拷贝 mouc 时须同时带 `runtime/mou_rt.h` 与 `runtime/mou_rt.o`；
  对象缺失报 E_BUILD_001 并提示先 `make runtime`。默认保留 C 是因为
  它先落地、是行为对照基准；自举时编译器自身用 asm 后端构建。
- `asm`（M4）：直出 x86-64 汇编（`build/<name>.s`，AT&T 语法），只调用
  系统 `as`/`ld`（可用环境变量 `AS`/`LD` 覆盖）组装链接，**构建过程
  不调用 cc**。链接的是预编译运行时对象 `runtime/mou_rt.o`——它由
  `make runtime` 用 cc 从 `runtime/mou_rt.c` 编译一次（bootstrap 存档，
  随仓库构建产出）；`mouc build --backend=asm` 本身不编译运行时，
  对象缺失时报 E_BUILD_001 并提示先 `make runtime`。链接还依赖系统
  crt 对象（crt1.o/crti.o/crtn.o）、libc 与动态链接器，mouc 在标准
  库目录里直接查找，不向 cc 查询。仅支持 Linux x86-64。
格式化：`./mouc fmt [--check] [-w|--write] file...`（`-` 读 stdin
输出到 stdout；--check 列出会变的文件并以 1 退出；-w 原地写回，
只许工作目录树内，越界报 E_IO_001）。token 流重排：注释与
f-string 逐字保留、只改空白；2 空格缩进、续行多一级、
`} else {`、超 80 列折行；结构重排（v1.9）：顶层含 ≥2 条语句
或含嵌套 if/while/for 语句的语句块（fn/if/else/while/for 的体）
强制展开、一语句一行，单语句块可内联，struct 声明/字面量、
record update、program/budget/caps 块不展开；作者断行其余保留
（只展开挤压、永不合并）。
语法无效文件以编译器诊断拒绝，语义错误不挡格式化。
语言服务器：`./mouc lsp`（stdio，JSON-RPC，Content-Length 分帧；
无参数，多余参数 usage 退出 2）。极简 LSP：initialize
（textDocumentSync=1 全量同步、documentFormattingProvider、
documentSymbolProvider、hoverProvider、definitionProvider、
completionProvider（triggerCharacters ["."]）、
referencesProvider、renameProvider（prepareProvider=true），
serverInfo 带版本）、initialized、
shutdown（回 null，之后请求回 -32600）、exit（shutdown 后
退出 0，未 shutdown 为 1）、未知请求 -32601、未知通知与
$/cancelRequest 忽略、initialize 前请求 -32002。
textDocument/didOpen/didChange（全量）/didClose 维护打开
文档表，每次 open/change 跑真 lexer/parser/sema（含 import
解析：主文档用内存文本，import 文件读磁盘，约束与 CLI
相同）并 publishDiagnostics（带 version，didClose 发空
诊断清除）；诊断 range 由 1-based 字节列换算 UTF-16 code
units（astral 字符 2 units），severity error=1/warning=2，
code 原样，expected/fix_hint/candidates/chain 拼进 message；
import 文件里的诊断发布到其 file URI 并在消失时清除；
非 file URI（如 untitled:）可打开检查但 import 不解析
（E_IMPORT_001）。textDocument/formatting 复用 fmt 核心，
返回单个全文档 TextEdit（已格式化或语法无效返回空数组）；
textDocument/documentSymbol 给顶层 program/struct/fn
（kind 2/23/12，range/selectionRange 位置准确）。
textDocument/hover 与 textDocument/definition（v1.10）：
光标标识符按 AST 位置分类解析——声明处、类型名/struct
字面量（按 struct）、标识符使用走作用域（参数、let/mut/for，
内层遮蔽外层，let 初始化器与 for iterable 看外层同名），
顶层 fn/struct 同文件先行、再经 loader 合并声明表解析
import（含传递）文件中的声明；hover 返回 markdown 代码块
（fn 头含 effects/requires/ensures、struct/program 原文、
param/let/mut 写明类型标注、for 变量），definition 返回
单个 Location（声明名字 range，跨文件带该文件 URI）；
字段/方法/effect 名、字符串/注释内、未知符号、非标识符、
未打开文档、语法无效文档都返回 null。
textDocument/completion（v1.11）：标识符位置返回候选数组
（label/kind/detail），来源为光标处作用域内局部（参数/
let/mut/for，遮蔽与声明后可见与语言一致）、同文件顶层
fn/struct/program、import（含传递）顶层 fn/struct、
stdlib 模块名、内置构造器（ok/some/none/unit）与类型名、
关键字；服务端按当前词前缀过滤、同名去重（内层遮蔽
外层只留内层），detail 为声明原文一行/模块名/内置/
关键字，不给推断类型。光标紧跟「模块名.」或带部分前缀
时只返回该模块成员（成员表与 sema 分发一致，detail 为
「模块.成员」）；局部遮蔽模块名、字段/方法位置（非模块
段的「.」后）回空数组。文档语法无效（打字中）退化为
token 扫描：顶层声明名 + 模块/内置/关键字，模块成员
照常，局部与 import 候选缺席。字符串/注释内（f-string
插值按字符串）、数字后、未打开文档回空数组 []。
textDocument/references（v1.11，v1.14 跨文件）：返回符号
的全部使用处 Location 数组，判定同一符号走与 hover/
definition 相同的解析（同名不同作用域不误报，字段/
方法/字符串/注释不算）；context.includeDeclaration 为
true 时含声明处，声明不在当前文档时跨文件声明
Location 排首位。顶层 fn/struct/program 在 initialize
给出工作区根（rootUri，或 workspaceFolders[0].uri，无则
rootPath；根不是目录按无根）时查整个工作区：递归扫描
根下 .mou（至多 512 文件、单文件 1 MiB、合计 16 MiB、
深度 16、检查条目 20000；跳过 vendor/ 与隐藏条目、不
跟随符号链接、语法坏文件跳过；打开文档与声明文件
始终纳入且打开文本优先于磁盘），以「声明文件 + 名字」
为身份，使用处须经 import（含传递，限用符号文件目录
树内同 loader 约束）解析到该声明才计入，局部遮蔽与
同名自声明不误报；无根时只查当前文档。局部符号始终
只查当前文档。未知符号/非标识符/未打开/语法无效回
空数组 []。
textDocument/prepareRename 与 textDocument/rename
（v1.12，v1.14 跨文件）：prepareRename 在可重命名符号
（顶层 fn/struct/program、局部 param/let/mut/for，含从
使用处触发）上返回 {range, placeholder}（光标 token 的
range 与当前名）；rename 返回 WorkspaceEdit
{changes: {<uri>: [TextEdit...]}}，edits 覆盖该符号全部
出现处（声明+全部使用，判定同一符号走与 references
相同的解析，遮蔽不串，含 f-string 插值与 record update
的 ..base），每个 edit 精确覆盖标识符。有工作区根时
顶层符号跨全部文件改（声明在 import 文件中亦可，扫描
界限与身份判定同 references）；无根时顶层符号只改当前
文档、声明在 import 文件中的符号不可 rename；局部符号
始终只改当前文档。字段/方法名、字符串/注释内、关键字、
未知符号、未打开、语法无效，prepareRename 与 rename
都回 null。newName 须为合法
标识符（首字符字母/下划线、后续字母数字下划线，ASCII
口径与 lexer 一致）且非关键字，struct 的新名还须大写
开头；非法回 JSON-RPC error -32602 不产生 edit（先判
可重命名性，不可重命名位置回 null 优先）。不做语义冲突
检测：改到同作用域已有声明同名时 edit 照常返回，可能
产生重复声明或遮蔽捕获。
file URI 百分号解码（含中文路径）。健壮性：畸形 JSON 回
-32700 并继续服务；缺失/非法/超大（>16MiB）Content-Length
为不可恢复分帧错误，回 -32700 后以 1 退出。工作区扫描每次请求重做、无缓存，
只认第一个 workspace folder 且根变化不跟随；无增量
同步，单线程顺序处理；
会话受 mouc 程序 cpu_ms 预算（600s 进程 CPU，空闲不计）
上限约束。lsp 只进 selfhost，bootstrap 存档无此命令；
通用 usage 文案因此不动。
包管理（v1.7.0 路径依赖、v1.13.0 git 依赖）：`./mouc vendor
[--check]`，vendoring + 内容哈希锁定，无注册中心、无版本解析。
项目根 `mou.json` 声明依赖（名字须 `[a-z][a-z0-9_-]*`），两种
来源恰选其一：路径依赖 `{"path": "../libx"}`（相对项目根、可指
树外）；git 依赖 `{"git": "https://host/libx.git", "rev":
"<40 位 commit>"}`。可选 `"subdir": "lib"` 选源内子目录（两种
来源都可）。git 规则钉死：URL 只许 `https://` 与 `file:///`
（拒 userinfo——凭证不进 manifest 与锁；拒 ssh/ext::/git:// 等
传输，git 运行前即 E_VENDOR_001）；`rev` 必须是完整 40 位
commit 哈希，分支/标签会移动、一律拒绝。同步时克隆到
`vendor/.git-tmp-<name>`、detached checkout 到 rev 并核对 HEAD
等于 pin、按路径依赖同规则拷贝、删临时克隆；git 以中和配置
运行（无用户/系统 config——无 insteadOf 重写与凭证助手、hooks
禁用、只许 https/file 传输、不交互提示），manifest 不能重定向
抓取或借 git 执行代码。失败可能留下临时克隆，下次运行先清理
（若被换成符号链接则拒绝删除、E_VENDOR_002，永不跟随链接删
项目外文件）。`mouc vendor` 把每个依赖的全部 `.mou` 文件按相对
布局拷进 `vendor/<name>/`（原子写；非 .mou 文件与 `.git/` 内
文件不拷；符号链接的 .mou 拒绝，E_VENDOR_002），并写
`mou.lock.json`（`{"version":1,"packages":{name:{"source":…,
"files":{rel:sha256}}}}`，git 依赖 source 记 `git+<url>#<rev>`、
有 subdir 时另记 `"subdir"` 字段；键排序、pretty 2 空格、确定性
字节）。重跑即同步：变更文件重写、`vendor/<name>/` 内不在新
集合的文件删除、manifest 里删掉的依赖按旧锁清掉其 vendor
目录。拷入后用既有 import 规则引用：
`import "vendor/libx/greet.mou"`（import 仍限主文件目录树内，
vendor 树随仓库提交后自包含）。`--check` 只验 vendor 树与锁
一致（缺失/被改/多余文件逐条 E_VENDOR_003 诊断、退出 1）且
manifest 与锁一致，不需要依赖源码在场、也不需要 git；源码
漂移靠重跑 `mouc vendor` 后看锁 diff。权限面：源经
io.read_dir("/") 读、写经 io.write_dir(".") 逐调用 containment
复查，永不写出项目树；mouc 新增 `git: proc.allow("git")` 能力，
只有 vendor 命令运行它。vendor 只进 selfhost，bootstrap 存档
无此命令。
两后端语言覆盖完全相同、行为一致（见「运行时行为」节的已知差异）；
生成汇编是确定性的：同一源码两次生成逐字节一致（无时间戳/路径/地址）。
**平台（v1.0 定版）：仅 Linux x86-64**，C 后端与 asm 后端均是。
ARM64 C 后端未验证——运行时是可移植 C、生成 C 无 x86 假设只是
未实测的预期，不承诺 ARM64 可用；asm 后端只有 x86-64 版。

## 兼容承诺（v1.0 起）

1.x 内：**错误码只增不改义**（已有码不删除、不改含义，新码可加）；
**诊断字段只增不删**（已有字段不删除、不改名、不改类型，新字段
可加；`expected`/`fix_hint` 的语义按本文档，`message` 散文措辞
不承诺逐字不变——按 `code` 与结构化字段修，不要解析 message）。
语法与语义的演进以加法式为主；任何行为变更（如将来内存回收
改变 `mem_mb` 计量口径）在 CHANGELOG.md 明示。破坏性变更升
major 版本。
失败在 stderr 输出单行 JSON 诊断（语义错误最多收集 20 个），以 1 退出。
每条诊断带 `file` 字段（源文件路径，词法规范化后的拼写；运行时诊断带触发点源位置，见「诊断格式」）。
警告（`level:"warning"`）不导致失败，但应修复。
可执行程序需要 `fn main(caps: Caps) -> Result<Unit, Err>`（或无参 main）；
main 返回 Err 时运行时把 Err 以 JSON 打到 stderr 并以 1 退出，成功以 0 退出。
结构化 panic（契约违反、cpu/mem 预算超限、递归深度超限、索引/算术错误）
同样输出单行 JSON 到 stderr，以 3 退出。

## 程序结构

顶层只有四种声明：`import`、`program`（至多一个）、`fn`、`struct`。
无嵌套定义、无类、无全局变量。

## 模块（M5）

```mou
import "lexer.mou"
import "sub/parser.mou"
```

- `import "path"` 必须写在文件顶部、其它声明之前；路径相对**导入它的文件**所在目录，
  必须是相对的 `.mou` 路径。被导入文件可以再 import（传递闭包）。
- **平铺合并**：所有文件的 `fn`/`struct` 进同一个平铺命名空间，调用不带模块限定名
  （`point_sum(p)`，不是 `lib.point_sum(p)`）。代价：全程序名字必须唯一；
  重名报 E_SEMA_008，诊断 `file` 是第二处定义，message 带第一处 `file:line`。
- `program`/`budget`/`caps` 只许在主文件（命令行给的那个）；导入文件里出现报 E_IMPORT_004。
- 同一文件被多处 import（菱形）只合并一次（按 realpath 去重）；循环 import 报
  E_IMPORT_002，message 带完整链。文件不存在 E_IMPORT_001。
- 作用域安全：import 解析后必须留在**主文件所在目录树**内——`../` 逃出报 E_IMPORT_003，
  符号链接指向树外同样报 E_IMPORT_003（realpath 复查）。树内 `../` 合法
  （如 `sub/deep.mou` 里 `import "../lib.mou"`，主文件在树根）。
- 合并顺序确定：深度优先前序——文件自身声明在前，其 import 按书写序在后；
  AST 与生成代码因此确定（同源码同拼写路径两次生成逐字节一致）。

```mou
program price_watch {
  budget { cpu_ms: 5000, mem_mb: 64, net_bytes: 1048576 }
  caps { net: net.allow("api.example.com"), out: io.write("report.md") }
}
```

- `budget` 字段只有 `cpu_ms` / `mem_mb` / `net_bytes`，值必须是非负整数字面量，
  每字段至多写一次（重复/溢出报 E_SEMA_013）。**未声明的字段不强制（无上限）**，
  声明为 0 表示零额度。强制语义见「预算强制」节。
- `caps` 声明能力，值只能是能力构造器且作用域是字符串字面量：
  `net.allow("host")`→`Net`（直连）、
  `net.allow_via_proxy("host", "http://proxy:3128")`→`Net`（经字面量代理出口，
  第 5 轮）、`net.allow_via_env_proxy("host")`→`Net`（经环境代理出口，
  第 5 轮；三者语义与安全边界见运行时行为）、
  `io.write("path")`→`IoWrite`、`io.read("path")`→`IoRead`、
  `io.write_dir("dir")`→`IoWriteDir`、`io.read_dir("dir")`→`IoReadDir`（M5 目录作用域，见下）、
  `clock.system()`→`Clock`、`rand.system()`→`Rand`、`proc.allow("cmd")`→`Proc`、
  `args.system()`→`Args`、`sys.system()`→`Sys`（M6：进程/宿主交互，见下）。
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
- 效应只有：`pure`、`io.read`、`io.write`、`net`、`clock`、`rand`、`proc`、`args`、`sys`。
  `pure` 不能与其它效应同列，也不能带 `@limit`。同一效应重复声明时 `@limit`
  必须一致（E_SEMA_009）。`args` 独立于 `proc`：读命令行参数不等于能起进程，
  最小权限分开授权。
- **效应覆盖**：调用方效应集必须覆盖被调用方；直接用能力方法也一样
  （`Net.get`/`Net.request` 需 `net`，`*.narrow` 需该能力自身效应，`IoWrite.write`/`IoWriteDir.write` 需 `io.write`，
  `IoRead.read`/`IoReadDir.read`/`IoReadDir.list_dir`/`IoReadDir.walk` 需 `io.read`，
  `Clock.now` 需 `clock`，`Rand.int` 需 `rand`，`Proc.run` 需 `proc`，
  `Args.list` 需 `args`，`Sys.*` 需 `sys`，
  `IoReadDir.realpath/stat/stat_size/stat_mtime` 需 `io.read`，
  `IoWriteDir.mkdir/append/rename/remove` 与 `IoWrite.append/remove` 需 `io.write`；
  第 6 轮句柄：`open_reader/Reader.*` 需 `io.read`，
  `open_writer/open_appender/open_atomic/write_atomic/lock/try_lock` 与
  `Writer/AtomicWriter/Lock.*` 需 `io.write`；每句柄操作各扣一次 `@limit`
  （`next_line` 逐行扣、`next_lines` 逐 chunk 扣，写长批处理时留意）。
  第 7 轮：`Net.open_session/NetSession.*/Pager.*` 需 `net`
  （重试的每次 attempt 各扣一次 `@limit`，见运行时行为），
  `Clock.now_ms/sleep_ms` 需 `clock`。
  违反报 E_SEMA_004 并给出传播链。
- **`@limit=N` 语义**：该函数**每次调用（激活）期间**，该效应的原始操作
  （能力方法调用，含被调用函数里发生的）至多 N 次；每次新调用重新计数，
  不是全程序累计。嵌套激活各自计数、同时扣费（外层帧也为内层操作扣费）。
  尝试即计数（之后因作用域等失败也算）。超限时该操作不执行：
  返回 Result 的操作（net/io/proc）得到 Err `E_BUDGET`；不返回 Result 的
  （clock/rand/args）结构化 panic `E_BUDGET`、退出码 3。
- 反例：`effects []` 的函数调用 `effects [net]` 的函数（E_SEMA_004）。
- 无重载、无默认参数；参数个数必须精确匹配（E_SEMA_003）。

## 契约

- 签名区：`requires <Bool>` / `ensures <Bool>` 写在返回类型与 effects 之后、函数体之前，可多条。
  `ensures` 里可用 `result` 指代返回值（`requires` 里没有 `result`）。
- 体内兼容写法：`require <Bool>` / `ensure <Bool>` 作为语句。
- 契约必须是 `Bool`，否则 E_SEMA_011。反例：`requires x`（x 是 Int）。
- 签名区与体内 `ensure` 都可使用 `result`；契约里可写结构体字面量
  （结构体名必须大写开头，如 `P { x: 1 }`，小写名后跟 `{` 是块不是字面量）。
- **运行时检查（M3）**：`requires` 在函数入口按声明序检查；`require` 与
  不含 `result` 的体内 `ensure` 在语句处立即检查；含 `result` 的体内
  `ensure` 在语句执行时捕获所引用变量的值、登记为延迟检查，在函数
  epilogue 按登记序检查（每次执行登记一条，循环里执行多次就查多次）；
  签名区 `ensures` 在 epilogue、延迟检查之后按声明序检查。
  所有返回路径都过 epilogue，包括 `?` 传播 Err 的路径（`ensures` 拿到
  的 `result` 就是那个 Err）。
- 违反任一契约：stderr 单行 JSON `E_CONTRACT_001`（含 `function`、
  `contract`（requires/ensures/require/ensure）、契约的 line/col），退出码 3。
- **契约必须纯**：契约表达式只能调用 pure 函数，不能用能力方法、
  有效应函数或 `?`，违反报 E_SEMA_014（与函数声明了什么效应无关）。
- 有效应但无任何契约的函数触发警告 W_LINT_001。给它加至少一条契约。

## 类型

基础：`Int` `Float` `Bool` `Str` `Bytes` `Unit`、`Json`（M8：json.parse 的树值，见内置模块）。复合：`List<T>`、`Map<Str, T>`（键只能 Str）、
`Option<T>`、`Result<T, E>`、用户 `struct`、能力类型 `Net/IoRead/IoWrite/IoReadDir/IoWriteDir/Clock/Rand/Proc/Args/Sys`、
流式/原子/锁句柄类型 `Reader/Writer/AtomicWriter/Lock`（第 6 轮，只能由能力方法
打开、不可伪造，见运行时行为）、net 会话/分页句柄 `NetSession/Pager`
（第 7 轮，同为能力方法打开、不可伪造）、
`Caps`（caps 集合，须先在 program 块声明 caps）、`Err`（`.code: Str`、`.message: Str`）、
`Response`（`.body: Str`、`.status: Int`、`.headers: Str` 原始响应头块）、
`ProcResult`（`.exit_code: Int`、`.stdout: Str`、`.stderr: Str`）。

**无隐式转换。** 正例 `"price=" + price.str`、`f"price={price}"`；反例 `"price=" + price`（E_SEMA_002）。
`.str` 可用于 Int/Float/Bool/Str（Str 上是恒等）；结构体字段名为 `str`/`len` 时字段优先。
`.len` 可用于 Str/Bytes/List/Map，返回 Int（Json 用 `json.len`）。

结构体：

```mou
struct Point { x: Int, y: Int }
fn f(p: Point) -> Int { return p.x }
fn g() -> Point { return Point { x: 1, y: 2 } }
```

字面量必须给全所有字段、无重复、无未知字段（E_SEMA_006/008）。字段不可赋值。结构体名必须大写开头。
**record update**（v1.3）：`{ ..p, x: 3 }` 以已有结构体值为基、只写改动的字段，
类型由基值决定（不写类型名）；基值只求值一次，override 按书写序求值；
`{ ..p }` 是拷贝。未知字段 E_SEMA_006、重复 E_SEMA_008、基值非结构体
E_SEMA_010。累加器线程化用它代替逐字段重写：
`stats = { ..stats, warns: stats.warns + 1 }`。

## 变量与语句

```mou
let x = 1          // 不可变，类型推断
let y: Int = 2     // 标注须与初值一致
mut total: Int = 0
total = total + 1  // 只有 mut 可赋值
```

- 给 `let` 变量或参数赋值报 E_SEMA_007。字段/索引赋值不支持（E_SEMA_007）。
- 同作用域重声明 `let`/`mut`（含与参数同名）报 E_SEMA_008；嵌套块里遮蔽外层合法。
- 字符串字面量无长度上限；`\0` 不支持，字面量不能含 NUL 字节（E_LEX_004），源码文件含 NUL 同样拒绝。
  运行时 Str 是长度计数字节串：io/net 读入与 `enc.*_decode` 产出的 Str 可含 NUL 等任意字节
  （字节透明，`.len`/相等/哈希/编码都按字节）；把含 NUL 的 Str 当路径/URL 用仍被能力层拒绝。
- `if <Bool> { } else { }`、`while <Bool> { }`：条件必须是 Bool，无真值性（E_SEMA_011）。
- `for x in <List<T>> { }`（第 2 轮）：遍历列表，`x: T` 为每轮新建的
  不可变绑定（遮蔽同名外层变量）；迭代对象只求值一次，循环中对原
  列表的修改不影响已绑定的快照语义（值语义）。`break`/`continue`
  在 `while`/`for` 内可用，循环外 E_SEMA_007。`for`/`in`/`break`/
  `continue` 是关键字；`_for_xs_N`/`_for_i_N` 为保留临时名。
- `return <expr>` 类型必须与签名一致（E_SEMA_002）；非 Unit 函数必须全路径 return（E_SEMA_012）：if 必须有 else 且两支都 return，while 内的 return 不算保证。
- 语句间分号可选。注释 `//`。

## 表达式

- 字面量：整数、浮点、`"字符串"`（转义 `\n \t \r \" \\`；`\0` 报 E_LEX_004）、
  `true`、`false`、`unit`、列表 `[1, 2, 3]`（元素同型，E_SEMA_002）。
- **字符串插值**（v1.3）：`f"total={n} ok={flag} name={name}"`，`f` 与引号紧邻。
  `{expr}` 内是完整表达式（可嵌套 f-string、结构体字面量、含 `}` 的字符串字面量），
  只许标量 Int/Float/Bool/Str（等价 `(expr).str` 拼接；List/Map/结构体等报
  E_SEMA_006，先显式格式化，如 `{float.format_fixed(x, 2)}`）。
  `{{`/`}}` 是字面花括号；孤 `}`、空 `{}`、插值未闭合报 E_LEX_005。
  插值内字符串的引号不转义：`f"{str.replace(x, "a", "b")}"` 形（同 Python 3.12）。
  无格式规格（`{x:.2f}` 不支持）；插值内不能写 `//` 注释（单行字符串）。
  求值序与 `+` 拼接链相同（asm 左到右；C 后端由 cc 决定，见已知差异）。
- 运算：`+ - * / %`（% 仅 Int）、比较 `< <= > >=`（同型数字或两 Str）、
  `== !=`（同型）、`&& ||`（Bool）、一元 `-`（数字）、`!`（Bool）。
  `Str + Str` 是拼接；`Int + Float` 是错误（E_SEMA_002），先显式转换（`int.to_float`/`float.to_int`，M8）。
  整数除法/取模向零截断；除零/取模零 panic E_ARITH_001；`INT64_MIN / -1` 回绕为 `INT64_MIN`、`INT64_MIN % -1` 为 0（定义回绕，不 UB）。
- 索引：`list[i: Int]`、`map[k: Str]`。`list.get(i)`→`Option<T>`，`map.get(k)`→`Option<T>`。
- 构造器：`ok(v)`→`Result<T, Err>`、`err(e)`→`Result<_, E>`、`some(v)`→`Option<T>`、`none()`→`Option<_>`。
- `expr?` 只用于 `Result<T, E>`，得到 `T`；所在函数必须返回 `Result<_, E>` 且错误类型一致（E_SEMA_010/002）。
- 内置模块（一种操作一个入口，模块形式；同名局部变量遮蔽模块名）：
  - `json.int(body, key)` / `json.str` / `json.float` / `json.bool` → `Result<T, Err>`：
    扁平键查找（旧入口保留）。树形数据用下面的 json.parse 一组。
  - `json.parse(body)`→`Result<Json, Err>`（M8）：真递归下降解析
    object/array/string（`\u` 转义含 surrogate pair）/number/true/false/null。
    重复 object key 后者胜（last wins）；嵌套超过 512 层 Err `E_JSON_002`
    （不爆栈、不截断）；整数溢出 Int 时落到 Float 表示；尾随字符 Err。
    `json.get(j, key)`→`Result<Json, Err>`：object 按 key，array 用十进制
    index 字符串（如 `json.get(j, i.str)`）；`json.keys(j)`→`List<Str>`
    （object 键升序，非 object 返回空表）；`json.len(j)`→`Int`
    （object/array 条目数、Str 字节长、其它标量 0）；
    `json.as_int/as_str/as_float/as_bool(j)`→`Result<T, Err>` 取标量
    （as_float 接受 Int 并转换，其余严格，类型不符 E_JSON_002）。
    Json 可存入结构体/List，深相等按树比较。
    类型查询与序列化（通用性第 2 轮）：`json.type_of(j)`→`Str`
    （`"object"/"array"/"string"/"int"/"float"/"bool"/"null"`）、
    `json.is_null(j)`→`Bool`（缺失 vs null 不再靠双探针）、
    `json.stringify(j)`→`Str`（紧凑、object 键升序确定性输出、
    字符串转义、Float 必带 `.` 或指数如 `80.0`、NaN/inf 输出
    `null`）。构造器：`json.from_str/from_int/from_float/from_bool(v)`、
    `json.null()`、`json.object()`（空 object）、
    `json.array(xs: List<Json>)`、`json.put(j, key, v)`→
    `Result<Json, Err>`（返回新 object 不改原树、重键后者胜、
    非 object 为 E_JSON_002）。
    第 3 轮：`json.stringify_pretty(j, indent)`→`Str`（indent
    clamp [0,16]；**保留插入序**，同 Python `dumps(indent=N)`，
    分隔符 `, `/`: `、空容器 `{}`/`[]`；与 stringify 的键升序
    canonical 形并存，报告用 pretty、确定性比较用 stringify）、
    `json.items(j)`→`List<Json>`（array 元素序；object 值按
    键升序与 keys 配对；标量空表）、
    `json.get_int/get_str/get_float/get_bool(j, key)`→
    `Result<T, Err>`（get+as_* 一步，错误码同 as_*）。
  - `str.find(haystack, needle, start)`→`Int`：从字节偏移 `start` 起首次出现位置，
    无则 -1；空 needle 在 clamp 后的 start 处命中。`start` 是重复扫描（HTML 表格、lexer）
    的唯一入口，不用切片再找。
  - `str.rfind(haystack, needle, start)`→`Int`（v1.15）：字节偏移 `start` 起**最后**
    一次出现位置，无则 -1；`start` clamp 到 [0, len]，空 needle 返回 `len`（串尾位置），
    needle 比 haystack 长返回 -1。取路径末段、扩展名、日志末次出现用它，不用反转串再找。
  - `str.slice(s, start, end)`→`Str`：字节区间 [start, end)，两端 clamp 到 [0, len]，
    start>end 得 `""`，永不 panic。切 UTF-8 多字节字符中间会得到非法 UTF-8 字节串，
    按字节处理时自负其责。第 6 轮起 slice/trim/char_slice 与 split 字段、re 捕获组
    都是**视图**（不拷贝，值语义不变）；唯一新可观测是与借用行同寿命（见下）。
  - `str.copy(s)`→`Str`（第 6 轮）：显式 owned 拷贝，保留借用行/视图时用。
  - `str.byte_at(s, i)`→`Int`：第 i 字节（0..255），越界 -1。lexer 按字节遍历用它
    （配合 `.len`），没有 chars 迭代器。
  - `str.intern(s)`→`Str`：驻留，内容相等的串共享一份规范副本（符号表用）；
    值语义不变，`==` 本来就按内容比。
  - `str.to_int(s)`→`Result<Int, Err>`：严格解析，可选 `-` + 纯数字、全串匹配；
    空格/`+`/下划线/溢出都是 Err `E_STR_001`，不回绕。
  - `str.split(s, sep)`→`List<Str>`（M8）：按 sep 切分，Python 语义——
    空 sep 返回 `[s]`；尾随 sep 产生尾随 `""`；`""` 按非空 sep 切得 `[""]`。
  - `str.trim(s)`→`Str`（M8）：去首尾 space/tab/CR/LF。
  - `str.contains(s, sub)`→`Bool`（M8）：子串包含（空 sub 为 true）。
  - `str.join(xs, sep)`→`Str`（M8）：`xs: List<Str>` 以 sep 连接。
  - `str.to_float(s)`→`Result<Float, Err>`（M8）：严格格式，可选 `-`、
    数字、可选小数/指数、全串匹配；空格/`+`/inf/nan/hex 都是 Err
    `E_STR_001`；溢出为 Err，不静默变 inf。
  - `str.replace(s, from, to)`→`Str`（第 2 轮）：非重叠左到右替换；
    空 `from` 在每字节边界插入 `to`（Python/Go/Rust 语义）。
    `str.lower(s)`/`str.upper(s)`→`Str`：仅 ASCII 折叠，非 ASCII
    字节原样通过。`str.starts_with(s, prefix)`/
    `str.ends_with(s, suffix)`→`Bool`。`str.split_whitespace(s)`→
    `List<Str>`：space/tab/CR/LF 连续段切分，无空字段、首尾空白忽略。
    第 3 轮：`str.pad_left(s, width, fill)`/`str.pad_right`→`Str`
    （字节宽，fill 重复截断到宽，空 fill 不 pad，已达宽原样）、
    `str.repeat(s, n)`→`Str`（n≤0 得 `""`，超大 panic
    `E_STR_002`）、`str.format(template, args: List<Str>)`→`Str`
    （`{}` 顺序替换、`{{`/`}}` 字面花括号；占位与参数数不匹配
    或孤花括号 panic `E_STR_002`；模板复用/运行时拼模板用它，
    固定文案优先 f-string 插值）。
    码点视图（第 5 轮）：`str.char_len(s)`→`Int`、
    `str.char_slice(s, start, end)`→`Str` 按 Unicode 码点计数/切片
    （中文「字数」、不切碎字符的截断用它；clamp 语义同 `str.slice`，
    永不 panic）。**字节语义仍是主语义**：`.len`、`str.slice/find/
    byte_at`、pad 宽度都是字节（`"价格".len` = 6、
    `str.char_len("价格")` = 2）。合法 UTF-8 序列算一个码点；
    非法字节（坏首字节、坏/截断续字节、overlong、代理区、
    >U+10FFFF）逐字节各算一个单位，计数全定义、合法串切片结果
    仍合法。组合记号是独立码点，不做 grapheme 合并。
  - `int.to_float(i)`→`Float`、`float.to_int(f)`→`Int`（M8）：显式转换；
    float.to_int 向零截断、饱和到 Int 范围、NaN 得 0，无 UB。
  - `float.format_fixed(x, digits)`→`Str`（M8）：定点格式化，digits
    clamp 到 [0, 17]，printf 舍入（如 `float.format_fixed(2.5, 0)` 得 `"2"`）。
    第 3 轮数学：`int.abs/min/max`（abs(INT64_MIN) 回绕）、
    `float.abs/min/max`（NaN 被忽略，同 fmin/fmax）、
    `float.floor/ceil/sqrt`（负数 sqrt 为 NaN）、
    `float.round(x, digits)`（half away from zero，非 Python
    banker's；digits clamp [-15,15]）、
    `float.format_signed(x, digits)`（恒带符号的 format_fixed，
    报告 `+x.x%` 形；负数/-inf/nan 保持原形）。NaN/inf 的
    `.str` 与 format_fixed 规范为 `nan`/`inf`/`-inf`。
  - `list.push(xs, v)`→`List<T>`：返回追加后的新表头，**必须赋值回去**
    （`xs = list.push(xs, v)`，xs 须 `mut`）。底层数组容量够时复用（摊销 O(1) 建表），
    旧表头长度不变、看不到追加。没有 append 别名。
  - `list.sort(xs)`→`List<T>`：新表，稳定排序；只许 `List<Int>`/`List<Str>`
    （Float 的 NaN 无全序，结构体先抽键排序再查表）。
  - `list.sort_by(xs, keys)`→`List<T>`（M8）：按同长度 `keys: List<Int>`
    或 `List<Str>` 稳定升序排 xs（平行表同序重排）；降序用负 Int keys；
    长度不一致 panic `E_INDEX_001`，不静默截断。
  - `list.slice(xs, start, end)`→`List<T>`（第 2 轮）：clamp 语义同
    `str.slice`，永不 panic。`list.reverse(xs)`→`List<T>`、
    `list.remove(xs, i)`→`List<T>`（新表不改原表；越界 panic
    `E_INDEX_001` 同索引）、`list.contains(xs, v)`→`Bool`、
    `list.index_of(xs, v)`→`Int`（深相等、首个下标、无则 -1）。
    第 3 轮：`list.unique(xs)`→`List<T>`（首现序、深相等、
    O(n²)）、`list.sum/min/max(xs)`（仅 `List<Int>`/
    `List<Float>`，返回元素类型；空 sum 为 0/0.0，空 min/max
    panic `E_INDEX_001`）。
  - `map.empty()`→`Map<Str, T>`（由标注推断）；`map.put(m, k, v)`→`Map<Str, T>`：
    同 push，返回新表头须赋值回去。M8 起底层是持久化 treap（键哈希
    优先级）：put 只路径拷贝 O(log n) 节点、不整表拷贝，旧表头看不到
    更新、分支独立，值语义不变。
  - `map.keys(m)`→`List<Str>`：键升序——唯一的确定性迭代序（Map 本身无迭代语法）。
    第 3 轮 Counter helper：`map.bump(m, key, by)`→
    `Map<Str, Int>`（计数加 by，缺键从 0 起，须赋值回去）、
    第 6 轮原地版 `map.put_in_place(m, k, v)` / `map.bump_in_place(m, k, by)`：
    变异 treap、已有键零分配、新键插入时拷贝 key 一次（借用行 slice 做 key 安全），
    长批处理计数器用它。**代价是别名**：调用后旧表头视为无效（可能观察到更新），
    只用于不保留旧值的线程化累加器；`put/bump` 保持完整值语义、旧表头不变、
    `map.values(m)`→`List<T>`（键升序，与 keys 配对）、
    `map.remove(m, key)`→新 Map（缺键不变、原表不变）、
    `map.keys_by_value(m: Map<Str, Int>)`→`List<Str>`（值降序、
    平局键升序，即 Counter.most_common 序）。
  - `err.make(code, message)`→`Err`：构造错误值（`return err(err.make("E_X_001", "..."))`）；
    读字段 `.code`/`.message`。错误码命名自负其责，别冒充内置码。
  - `option.or(opt, fallback)`→`T`：Some 取值、None 取 fallback（fallback 总是求值）。
    取 Option 值靠它（无 match/if-let）；`map.get`/`list.get` 的值靠它取出。
    `option.unwrap(opt)`→`T`（第 7 轮）：Some 取值、None 结构化 panic
    `E_OPTION_001`（退出 3，同索引越界类）——给 `Option<Response>`/
    `Option<Lock>` 这类无可构造 fallback 的类型用，先 `is_some` 再 unwrap。
    存在性测试（第 2 轮文档化）：`option.is_some(opt)`/`option.is_none(opt)`→`Bool`
    （`opt != none()` 亦可，但优先用命名入口）。
  - `result.is_ok(r)`→`Bool`（M6）：不传播地检查 Result 是否 Ok，值仍靠 `?` 取
    （先 `result.is_ok` 分支、再 `r?`）。编译器把 io/proc 失败映射成自己的诊断靠它。
    三个入口分工：`is_ok` 分支检查、`error` 取 Err、`or` 给容错默认值（下条）。
  - `result.error(r)`→`Option<Err>`（第 2 轮）：Err 侧可达——Ok 时
    `none()`、Err 时 `some(err)`，批处理可 log-and-continue：
    `let e = result.error(r)` 后 `option.is_some(e)` 分支读
    `option.or(e, err.make("", "")).code/.message`，不必整批 `?` 中止。
  - `result.or(r, fallback)`→`T`（v1.15）：Ok 取值、Err 取 fallback（fallback
    总是求值，与 `option.or` 对称；fallback 类型须与 Ok 类型一致）。容错默认值形态
    （配置读不到用默认、单项失败不拖垮整批）用它，不必先 `is_ok` 分支再 `?`。
  - `time.format(epoch, fmt)`→`Str` / `time.parse(s, fmt)`→
    `Result<Int, Err>`（第 2 轮）：UTC、公历，token 只有
    `%Y %m %d %H %M %S %%`（零填充）；parse 校验范围含闰年、
    失败 `E_TIME_001`；不查时区库，结果跨机器确定。`clock.now()`
    给 epoch 秒，格式化靠它。固定偏移（第 5 轮）：
    `time.format_offset(epoch, fmt, offset_minutes)`→`Str` /
    `time.parse_offset(s, fmt, offset_minutes)`→`Result<Int, Err>`
    ——offset 为 UTC 以东分钟数（480 = UTC+8、345 = UTC+5:45），
    clamp 到 ±24 小时；偏移后走同一民用历法换算，日/月/年/闰日
    进位精确，parse_offset 是其逆。无时区库/夏令时：偏移由调用方
    给（如报告时间戳标 CST 就传 480 并在 fmt 里写明）。
  - `re.find_all(text, pattern)`→`Result<List<Str>, Err>`、
    `re.is_match(text, pattern)`→`Result<Bool, Err>`（搜索非全匹配，
    全匹配写 `^...$`）、`re.replace(text, pattern, repl)`→
    `Result<Str, Err>`（repl 是字面量，无反向引用）（第 2 轮）：
    正则子集编译为 Thompson NFA 无回溯模拟——固定 pattern 下
    O(输入字节 × 状态数)，无 ReDoS；匹配为左most-最长
    （POSIX 式，非 Python 左most-先行；贪婪/懒惰后缀接受但忽略）。
    字节语义：`.` 为除 `\n` 外任意字节，`\d\w\s` 为 ASCII 类。
    支持字面量、`.`、`[a-z]`/`[^...]`（类内转义）、
    `\d\w\s\D\W\S`、`\n\t\r`、转义标点、`^ $`（文本首/尾，
    `$` 亦匹配尾随换行前，同 Python）、`\b \B`、`(...)`、
    `(?:...)`、`|`、`* + ? {m} {m,} {m,n}`（m,n ≤ 1000）。
    不支持反向引用/环视/命名组/标志；非法 pattern 或展开超过
    8192 状态为 `E_RE_001`；长扫描有 cpu 预算检查点。pattern
    编译有 16 项缓存，per-line 调用不必手 hoist。
    捕获提取（第 3 轮）：`re.captures(text, pattern)`→
    `Result<List<Str>, Err>`（首匹配 `[whole, g1, ...]`，无
    匹配空表）、`re.find_captures`→`Result<List<List<Str>>, Err>`。
    整匹配与 find_all 的 leftmost-longest 完全一致；组跨度按
    pattern 序/贪婪优先在该跨度内提取（非 POSIX
    longest-submatch、非 Python leftmost-first）；未参与或空组
    为 `""`，重复组取最后一次迭代；组数上限 32。`.` 不匹配
    `\n` 且无 DOTALL 标志，跨行懒惰捕获不可用。
    `re.captures_borrowed(text, pattern)`→同 `re.captures`
    签名与匹配语义，但结果为借用视图：复用静态缓冲、零
    GC/arena 分配，适合逐行长批处理；**下一次
    `re.captures_borrowed` 调用使上次结果失效**（与
    borrowed Reader 行同理），要保留先 `str.copy`。
  - `csv.parse(body)`→`Result<List<List<Str>>, Err>`（第 3 轮）：
    RFC 4180/Python excel 语义——引号仅字段首有效、双写引号、
    引号内嵌逗号/换行、CRLF/LF/CR 行尾、空行得 `[]`、尾随
    行尾无额外行、空输入得 `[]`；未闭合引号 Err `E_CSV_001`
    （Python strict=True 行为，默认 csv 模块会静默接受）。
    `csv.format_row(fields: List<Str>)`→`Str`：含 `,"` CR LF
    才加引号、双写引号、无尾随换行；单空字段得 `""` 以区别
    空行；与 parse 往返一致。
  - `html.unescape(s)`→`Str`（第 3 轮）：HTML4 命名实体 +
    apos、数字引用（十进制/十六进制，分号可选）、legacy 集
    （amp/lt/gt/quot/copy/reg/nbsp/not）可无分号最长前缀、C1
    0x80–0x9F 经 windows-1252 表映射、无效码点得 U+FFFD、
    未知实体字面通过。`html.strip_tags(s)`→`Str`：去 `<...>`
    （标签内引号感知、注释去除）；非标签起始的 `<` 与未闭合
    标签字面保留；script/style 文本保留、不解实体（与
    unescape 组合）；非 HTML parser。
  - `hash.sha256(s)`→`Str`（第 8 轮）：小写 hex 摘要，下载校验对
    checksum 文件直接比对。`hash.sha1(s)`/`hash.md5(s)` 同形——
    旧校验和/旧签名兼容用，不是安全原语，新用途用 sha256。
    `hash.hmac_sha256(key, msg)`→`Str`（hex）、
    `hash.hmac_sha1(key, msg)`→`Str`：请求签名用；key 超过
    64 字节先哈希（RFC 2104）。要 base64 形签名就组合：
    `enc.base64_encode(enc.hex_decode(hash.hmac_sha256(k, m))?)`。
    全部纯函数、无效应，按输入字节算（含 NUL 的 body 可直接哈希）。
  - `enc.base64_encode(s)`→`Str`（第 8 轮）：标准字母表、带
    padding、无换行。`enc.base64_url_encode(s)`→`Str`：
    urlsafe 字母表（`-`/`_`）、不带 padding。
    `enc.base64_decode(s)`/`enc.base64_url_decode(s)`→
    `Result<Str, Err>`：严格解码——空白/换行不跳过、字母表
    不混用（标准版拒 `-_`、url 版拒 `+/`）、padding 位置与
    尾部位须规范（`Zh==` 这类非规范拼写拒绝），padding 可
    省略；违例 Err `E_ENC_001`，message 带字节偏移、
    `expected` 为 `valid base64`/`valid base64url`。
    `enc.hex_encode(s)`→`Str`（小写）、
    `enc.hex_decode(s)`→`Result<Str, Err>`（偶数长、大小写
    均可、无 `0x`/空白，违例 `E_ENC_001`）。
    `enc.url_encode(s)`→`Str`：RFC 3986 分量编码——
    unreserved（`A-Za-z0-9-_.~`）直通、其余 `%XX` 大写，
    空格是 `%20` 不是 `+`；拼查询串逐分量编码再 `&` 连接。
    `enc.url_decode(s)`→`Result<Str, Err>`：`%XX` 解码且
    `+` 读作空格（query/form 语义，与 encode 的 `%20`
    不对称、明示）；截断/非法 `%` 转义 Err `E_ENC_001`。
    解码结果可含 NUL（字节透明，见变量节）。
  - `glob.match(pattern, path)`→`Result<Bool, Err>`（第 8 轮）：
    纯函数路径模式匹配，path 是作用域相对路径（`walk` 的
    输出形）。`*` 匹配单个分量内任意串（不跨 `/`），`?`
    匹配一个码点（中文一字一个 `?`，同 `str.char_len`
    口径），`[...]` 匹配一个码点（范围 `[a-z]`、`!` 取反、
    `]` 作首字是字面量），`**` 作**完整分量**匹配零个或
    多个完整分量：`**/*.log` 命中 `a.log` 与 `x/y/a.log`，
    `a/**` 命中 `a` 本身与 `a` 下一切，`a/**/b` 命中 `a/b`。
    无隐藏文件特例（`*` 命中 `.hidden`）、大小写敏感、
    无转义机制（反斜杠是字面字节）。非法 pattern（空、
    绝对路径、空/`.`/`..` 分量、`**` 出现在分量内部、
    未闭合或逆序字符类）Err `E_GLOB_001`；非规范 path
    （绝对、空/`.`/`..` 分量）直接不匹配返回 `false`。
    DP 匹配，无指数回溯；pattern/path 超 4096 字节 Err `E_GLOB_001`。
  - 相等是深的：`[1,2]==[1,2]`、`some(p)==some(p)`、Map 与插入序无关地相等、
    结构体按字段递归相等（M5 前容器相等是表头字节比较，恒假，属 bug 已修）。
- 能力方法：`net.get(url: Str)`→`Result<Response, Err>`（不跟随重定向）；
  `net.request(method: Str, url: Str, body: Str, headers: List<Str>)`→
  `Result<Response, Err>`（第 2 轮：任意 method/body、请求头
  `"Name: value"` 列表、跟随至多 5 次重定向、响应头在
  `resp.headers`；语义与硬化见运行时行为）；
  net 会话（第 7 轮，重试/退避/限速）：
  `net.open_session(min_interval_ms, max_attempts, base_delay_ms,
  max_delay_ms, deadline_ms: Int)`→`Result<NetSession, Err>`；
  `session.get(url)` / `session.request(method, url, body, headers)`
  →`Result<Response, Err>`（语义同 `net.get`/`net.request`，外加
  策略）；`session.close()`→`Result<Unit, Err>`（幂等，关后操作
  Err `E_NET_003`）。分页（第 7 轮）：
  `session.open_cursor_pager(url_template, initial_cursor,
  cursor_field: Str, max_pages, max_bytes: Int)`→`Result<Pager, Err>`、
  `session.open_page_pager(url_template: Str, start_page: Int,
  items_field: Str, max_pages, max_bytes: Int)`→同；
  `pager.next_page()`→`Result<Option<Response>, Err>`（`none()` =
  分页结束，可重复调用）、`pager.close()`→`Result<Unit, Err>`。
  策略与防环语义见运行时行为。
  能力收窄（第 2 轮）：`cap.narrow(value: Str)`→`Result<同能力, Err>`
  （Net/IoRead/IoWrite/IoReadDir/IoWriteDir/Proc；只能收窄不能
  放宽，见运行时行为）；
  `out.write(s: Str)`→`Result<Unit, Err>`；`inp.read()`→`Result<Str, Err>`；
  目录作用域：`dir_out.write(rel_path: Str, s: Str)`→`Result<Unit, Err>`、
  `dir_in.read(rel_path: Str)`→`Result<Str, Err>`（作用域规则见运行时行为）；
  `dir_in.list_dir(rel)`→`Result<List<Str>, Err>`（M8，效应 `io.read`）：
  列作用域内目录（rel 为 `"."` 表作用域根，或相对子目录），返回排序后
  的名字（不含 `.`/`..`）；词法+realpath 包含复查，符号链接子目录
  不能列到作用域外（Err E_CAP_001）。
  `dir_in.walk(rel, max_depth, max_entries)`→
  `Result<List<Str>, Err>`（第 8 轮，效应 `io.read`，每次调用
  扣一次 `@limit`）：递归列目录，返回**作用域相对路径**
  （可直接喂 `read`/`rename`/`remove`），文件/目录/符号链接
  都列、排序升序，不含起始目录本身；rel 为 `"."` 或相对
  子目录（`sub/../sub` 规范化后作前缀）。`max_depth`
  [1, 64] 是搜索界（1 = 只列直接子项，更深的不列、不报错），
  `max_entries` [1, 1000000] 是预算：超限 Err `E_BUDGET`
  且不给部分列表（永不静默截断）；参数越界 Err `E_IO_003`。
  **符号链接只列不跟**：链接目录（指内指外都一样）不下钻，
  环路与链接逃逸都漏不出作用域外的名字；起始路径同
  `list_dir` 做词法+realpath 包含复查（链接指向作用域外
  Err `E_CAP_001`），打开后对 fd 再复查 realpath，下钻用
  `O_NOFOLLOW`（中途被换成链接的目录拒绝跟随）。子目录
  不可读/条目消失整次 Err `E_IO_002`，不给部分结果。
  批量找文件形态：`walk` 后逐条 `glob.match("**/*.log", p)?`。
  目录元数据（M6）：`dir_in.realpath(rel)`→`Result<Str, Err>`（规范路径，
  可指向作用域外——只暴露存在性与规范拼写、不暴露内容，编译器靠它诊断
  import 符号链接逃逸）、`dir_in.stat(rel)`→`Result<Int, Err>`
  （1 普通文件 / 2 目录 / 3 其它，缺失为 Err E_IO_002）、
  `dir_out.mkdir(rel)`→`Result<Unit, Err>`（在写作用域内建一层目录，
  已存在且是目录为 Ok）；
  追加/移动/删除（第 2 轮）：`dir_in.stat_size(rel)`→`Result<Int, Err>`
  （字节数）、`dir_in.stat_mtime(rel)`→`Result<Int, Err>`（epoch 秒，
  同 stat 元数据类）；`dir_out.append(rel, s)`→`Result<Unit, Err>`
  （永远追加、跨运行不截断，历史日志用它；同进程 append 后 write
  亦追加）、`out.append(s)`（单文件同理）、
  `dir_out.rename(from, to)`→`Result<Unit, Err>`（两端逐次复查含
  父目录 realpath；目标存在则覆盖；跨文件系统 E_IO_002）、
  `dir_out.remove(rel)`→`Result<Unit, Err>`（非递归：文件/链接
  unlink、空目录 rmdir、非空 Err）、`out.remove()`。
  rename/remove 作用于作用域内的链接本身，不动链接目标。
  `sys.exit(code: Int)`→`Unit`（永不返回，静默以该码退出——CLI 程序打印
  自己的诊断后以 1/2 退出靠它；返回 Err 会打印 JSON、panic 退 3）、
  `sys.env(name: Str)`→`Option<Str>`、`sys.cwd()`→`Result<Str, Err>`、
  `sys.exe_dir()`→`Result<Str, Err>`（可执行文件所在目录，定位随附
  runtime/ 靠它）、`sys.prog()`→`Str`（argv[0]，usage 信息用）；
  `clock.now()`→`Int`（epoch 秒）；`clock.now_ms()`→`Int`
  （第 7 轮：单调毫秒，只有差值有意义，测耗时/限速用）；
  `clock.sleep_ms(ms: Int)`→`Result<Unit, Err>`（第 7 轮：真睡眠，
  不烧 `cpu_ms` 预算；ms 不在 [0, 86400000] 为 Err `E_TIME_002`；
  退避/限速靠它，别忙等）；`rand.int(max: Int)`→`Int`；
  `args.list()`→`List<Str>`（argv 不含程序名，即 argv[1..]；无参数时空列表；
  效应 `args`，一种入口，没有 get）；
  `p.run(argv: List<Str>)`→`Result<ProcResult, Err>`（效应
  `proc`，见下）；`p.run_with(argv, stdin: Str, env: List<Str>,
  cwd: Str)`→同（第 3 轮：stdin 经 pipe 喂入、env 为
  `"K=V"` 叠加继承环境、cwd `""` 继承否则须为已存在目录；
  env 拒绝 `PATH` 与 `LD_`/`DYLD_` 键 `E_CAP_001`，见运行时
  行为）。
- `caps.<name>` 引用已声明能力；未声明报 E_SEMA_006 并给候选名。
- 未定义名字报 E_SEMA_001 并给 `candidates` 近似名——优先按候选修正拼写。
  成员访问/调用的 base 既非变量也非模块（如 `yaml.parse(...)`）
  时，诊断列出全部模块名。`for x in <非 List>` 报 E_SEMA_002
  并点名 for（desugar 临时量 `_for_xs_N` 不暴露；`_for_` 前缀
  为编译器保留）。
- 函数不是值，不能把函数名当变量用（E_SEMA_010）。

## 完整示例

见 `examples/price_watch.mou`。注意其中 `main` 无契约会触发 W_LINT_001 警告（不失败）。

## 预算强制（M3）

`program budget` 三字段运行时强制，未声明的字段无上限：

| 字段 | 计量 | 检查点 | 超限行为 |
|---|---|---|---|
| `cpu_ms` | 本进程 CPU 时间（CLOCK_PROCESS_CPUTIME_ID，不含子进程） | 函数入口、每轮 while 循环、长读循环 | 结构化 panic `E_BUDGET`，退出 3 |
| `mem_mb` | arena 驻留字节（第 6 轮口径，v1.4 起含 GC 回收：scratch/GC 复用不重复计数，整块死亡归还后扣减；含字符串拼接、容器装箱、响应/文件/proc 输出缓冲峰值） | 每次 arena 增长前（超限前先回收一次再判） | 结构化 panic `E_BUDGET`，退出 3（分配不发生） |
| `net_bytes` | `net.get` 响应 body 字节累计（不含响应头） | 每次响应；下载中途已确定超限即杀 curl | 该次 `net.get` 返回 Err `E_BUDGET`，body 丢弃不截断 |

cpu 检查摊销（M8）：检查点每 1024 次才读一次时钟（首次必查，
`cpu_ms: 0` 仍立即失败），超限检出延迟至多 1023 个检查点；超限仍
panic `E_BUDGET`，预算语义不变，只是精度放宽到该粒度。
**`mem_mb` 按 arena 驻留计（第 6 轮口径，v1.4 起 GC 回收，
v1.8 起分代，CHANGELOG 明示）**：运行时带保守式分代 GC
（栈/寄存器/全局为根，内部指针如 `str.slice` 视图也保活其
分配）：新分配为 young，minor 回收只标记 young 代、幸存者
晋升 old、old 代假定存活；major 全量 mark-sweep 周期性触发
（晋升量超阈值或 `mem_mb` 压力下 minor 不够时），整块死亡
归还只在 major。young 分配量超自适应上限（初始 8MiB，之后
按活集增长）或 bump 将超 `mem_mb` 时回收：死分配进
size-class free list 复用（不重复计数），整块死亡归还
OS 并扣减计数。所以预算按**峰值驻留/活集**估，不再按累计分配
估：逐行 `re.captures` 这类每轮产生新值但不保留的写法，活集小
即可用小预算跑长批处理（30 万次 captures、累计约 190MiB 分配，
`mem_mb: 32` 双后端通过，见 BENCH.md v1.4 节）；真正保留下来的
数据（整文件读+split 后全保留、持久化 `map.bump` 累积）仍按其
实际大小估。流式 `next_lines` + 视图 slice + `bump_in_place`
稳态仍是 O(chunk)，预算可按 chunk 大小估。`next_line` 每行仍有
Result/Option 装箱分配（asm 后端约 96B/行），长批处理优先
`next_lines`。宿主侧逃生口（非程序能力）：`MOU_GC=off` 关回收、
`MOU_GC_THRESHOLD_KB` 钉 minor 上限（强制频繁回收）、
`MOU_GC_STATS=1` 向 stderr 打每轮回收的活集/驻留（扩展字段
kind=minor|major、promoted、old；minor 的 live 为 young 活集，
major 为总活集，threshold 为 minor 上限）；AddressSanitizer
构建下回收自动关闭。
cpu/mem 在纯计算路径上没有 Result 可传播，故 panic；net 与 `@limit`
在 Result 路径上返回 Err——同一错误码 `E_BUDGET`，退出行为按路径区分
（Err 传播到 main 退出 1，panic 退出 3）。子进程（curl/proc）的 CPU 与
内存不计入 budget，curl 10 秒 / proc.run 120 秒超时（M6 起，自举编译器调 cc 编译自身生成的 C 需要）与输出上限约束（见运行时行为）。

## 诊断格式

```json
{"code":"E_SEMA_004","level":"error","file":"main.mou","line":11,"col":19,"message":"...","expected":"net","fix_hint":"...","candidates":[],"chain":"main -> fetch (missing effect net)","retry":false}
```

按 `code` 修，不要解析 message 散文。`candidates` 是名字修正候选；`chain` 是效应传播链。
运行时诊断（M8）同样带触发点 `file`/`line`/`col`（生成代码在能力/模块
调用、while、函数入口、索引、整数除法处记录位置）、message 含尝试值与
作用域（如尝试的 host/路径 + scope），`fix_hint` 非空。嵌套调用时位置
取最内层/最后求值的调用点。用户自造 Err（err.make）无捕获位置，
file 为 `""`、line/col 为 0。运行时诊断的 `expected`（M10 定版）：
`E_CAP_001` 填声明的 capability scope 原文（如
`"expected":"api.example.com"`、目录作用域填声明的目录、proc 填
声明的命令）；`E_BUDGET` 填上限描述（`"cpu_ms <= 5000"`、
`"mem_mb <= 64"`、`"net_bytes <= 1048576"`、
`"io.write @limit <= 1 in fn write_twice"`；宿主内存耗尽且未声明
`mem_mb` 时为空）。其它运行时码的 `expected` 为空字符串；
契约违反 `E_CONTRACT_001` 的 `expected` 是契约名（如
`"requires holds"`）。

## 错误码表

| 码 | 含义 |
|---|---|
| E_LEX_001 | 非法字符 |
| E_LEX_002 | 字符串未闭合 |
| E_LEX_003 | 未知转义 |
| E_LEX_004 | Str 含 NUL（\0 转义或源码含 NUL 字节） |
| E_LEX_005 | f-string 插值非法（孤 `}` / 空 `{}` / 插值未闭合；v1.3） |
| E_PARSE_001 | 期望某 token |
| E_PARSE_002 | 块未闭合 |
| E_PARSE_003 | program 块内容非法 |
| E_PARSE_004 | 效应标注非法（只支持 @limit=N） |
| E_PARSE_005 | 期望表达式 |
| E_PARSE_006 | 顶层非法声明 |
| E_IO_001 | 文件不可读 |
| E_IMPORT_001 | import 文件不存在/不可读 |
| E_IMPORT_002 | 循环 import（message 带链） |
| E_IMPORT_003 | import 路径非法或逃出主文件目录树（含符号链接逃逸） |
| E_IMPORT_004 | 导入文件里写了 program/budget/caps |
| E_VENDOR_001 | mou.json 缺失/非法（无 dependencies 对象、名字不合法、path/git 恰选其一违例、git URL 非 https/file 或带 userinfo、rev 非完整 40 位 commit、subdir 不合法） |
| E_VENDOR_002 | 依赖源不可用（路径非目录、无 .mou 文件、.mou 为符号链接、git 克隆/checkout 失败或 HEAD 与 pin 不符、临时克隆路径为符号链接） |
| E_VENDOR_003 | vendor --check 不一致（锁缺失/非法、manifest 与锁不符、vendored 文件缺失/被改/多余） |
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
| E_SEMA_014 | 契约表达式不纯（有效应调用或 ?） |
| W_LINT_001 | 有效应但无契约（警告） |
| E_BUILD_001 | build 失败：无 main / main 签名非法 / 运行时（.c 或预编译 .o）缺失 / 系统 crt 对象缺失 |
| E_BUILD_002 | 生成 C 后 cc 编译失败（诊断含生成文件路径） |
| E_BUILD_003 | asm 后端 as 组装或 ld 链接失败（诊断含生成 .s 路径） |
| E_CAP_001 | 运行时能力作用域拦截（host 不在白名单 / DNS 解析到私网 / 路径逃出目录作用域 / proc 命令形式非法 / 能力种类不符 / 字面量代理形式非法；message 带尝试值+scope，`expected` 为声明 scope 原文（代理能力为 host 部分，永不含代理凭据），fix_hint 非空） |
| E_IO_002 | 运行时文件打开/写入失败 |
| E_NET_001 | 运行时网络失败（curl 缺失或请求失败；含 env 代理未设置/形式非法时 fail-closed 拒绝，绝不回退直连） |
| E_NET_002 | net 会话/分页策略参数非法（open_session/open_*_pager 时校验，fail-closed 不发请求；`expected` 为合法范围，第 7 轮） |
| E_NET_003 | net 会话/分页协议失败（游标环路、分页非 2xx、页体形状不符、句柄已关/已失败；第 7 轮） |
| E_TIME_002 | clock.sleep_ms 时长不在 [0, 86400000]（第 7 轮） |
| E_OPTION_001 | option.unwrap 在 none() 上（结构化 panic，退出码 3；第 7 轮） |
| E_JSON_001 | json.* 键不存在 / json.parse 语法错误 |
| E_JSON_002 | json.* 值类型不符 / json.parse 嵌套超过 512 层 |
| E_BUDGET | 预算超限（cpu/mem/net_bytes/@limit；Result 路径为 Err 退出 1，panic 路径退出 3；`expected` 为上限描述，如 `mem_mb <= 64`） |
| E_CONTRACT_001 | 契约违反（结构化 panic，退出码 3，含 function/contract/line/col） |
| E_STACK_001 | 递归深度超过 8192（结构化 panic，退出码 3） |
| E_PROC_001 | proc.run 执行失败（无法 exec / 被信号杀 / 120 秒超时 / 输出超 16 MiB） |
| E_INDEX_001 | 运行时索引越界 / Map 键不存在（结构化 panic，退出码 3） |
| E_ARITH_001 | 整数除零/取模零（结构化 panic，退出码 3） |
| E_MAIN_001 | main 返回非 Err 类型的 Err |
| E_STR_001 | str.to_int/str.to_float 解析失败（格式非法/溢出） |
| E_RE_001 | re.* pattern 非法 / 不支持构造 / 展开超过 8192 状态 |
| E_TIME_001 | time.parse 格式不符 / 字段越界（含闰年校验） |
| E_CSV_001 | csv.parse 未闭合引号（第 3 轮） |
| E_STR_002 | str.format 占位/参数不匹配或孤花括号、str.repeat 超大（结构化 panic，退出码 3；第 3 轮） |
| E_ENC_001 | enc.*_decode 输入非法（字母表/空白/padding/百分号转义；message 带字节偏移，`expected` 为合法形描述；第 8 轮） |
| E_GLOB_001 | glob.match pattern 非法（空/绝对/空或 ./.. 分量/** 非整分量/字符类畸形；第 8 轮） |
| E_IO_003 | IoReadDir.walk 参数越界（max_depth [1, 64]、max_entries [1, 1000000]；超条目预算是 E_BUDGET；第 8 轮） |

## 运行时行为（M5，M8 更新）

- 能力在启动时按 program 块 caps 构建；每次效应调用运行时复查作用域：
  `net.get`/`net.request` 的 URL host 必须在 `net.allow("host")` 作用域内
  （精确 host，或 `"*.example.com"` 通配作用域匹配子域、不含裸后缀），
  否则 Err E_CAP_001（不发请求）。
  网络经系统 curl 子进程（无 shell），10 秒超时；`net.get` 不跟随重定向，
  `net.request` 跟随至多 5 次（301/302/303 改 GET 弃 body、HEAD 除外，
  307/308 保 method/body；相对 Location 按当前 URL 解析），**每一跳都
  重新复查** scheme/userinfo/host 作用域与 DNS 私网防护，跳出作用域的
  重定向 Err E_CAP_001 不跟随；非 http(s) scheme 的 Location（如
  `file://`）同样 E_CAP_001（不拼成相对路径），超过 5 跳
  E_NET_001（第 3 轮探针修复）。请求头逐条校验（`Name: value`、无
  CR/LF/NUL 注入、至多 64 条；`Host`/`Content-Length`/
  `Transfer-Encoding` 由运行时管理、禁止设置，违例 E_NET_001）；
  body 经 stdin 喂 curl（字节透明）。`net_bytes` 计每一跳 body，
  `@limit` 每次 request 计一次。curl 缺失返回 E_NET_001。
- **能力收窄 `narrow`（第 2 轮）**：声明作用域是审计上限，运行时值
  （args/env）只能把它收窄：io 目录收窄到子目录（`"."` 不变；
  收窄作用域由运行时规范化 join 计算、非原始字符串，符号链接
  子目录指向作用域外同样拒绝），net 收窄到作用域内单个 host
  （精确或通配作用域），单文件 io/proc 无子结构、只有等值可收窄。
  放宽一律 Err E_CAP_001（`expected` 为声明作用域）；收窄后每次
  操作仍对收窄作用域逐次复查。通用工具形态：声明
  `io.read_dir(".")`/`net.allow("*.example.com")` 为上限，
  启动时 `narrow(args[0])` 锁到本次目标。
  DNS rebinding 防护（M8，直连模式）：scope 是 IP 字面量（含私网/回环）
  视为显式声明，允许直连（本地测试用 `127.0.0.1`）；scope 是 hostname
  时运行时先解析，任一解析地址落入私网/回环/link-local/CGNAT/保留/
  多播/文档段（含 IPv4-mapped 私网）即 Err E_CAP_001（message 带 host
  与解析 IP），校验后以 curl `--resolve` 固定到第一个已校验地址
  （curl 不再重解析，无 TOCTOU），并 `--noproxy "*"` 防代理环境变量
  绕过。剩余边界：只固定第一个已校验地址、无多地址回退；TLS 仍按
  hostname 校验证书/SNI。URL 拒绝 userinfo 与非法 port；支持 IPv6
  字面量 `[::1]:port`。
- **代理出口（第 5 轮）**：agent 沙箱常见 fake-IP DNS + 代理出口形态
  （公共域名本地解析到 198.18.0.0/15 等基准段、只有代理能出网），
  直连模式在此整段不可用（第 4 轮 dogfood 实测）。出口形态必须在
  caps 里显式声明，默认直连、代理 env 单独出现不改变任何行为：
  `net.allow_via_proxy("host", "http://proxy:3128")` 代理 URL 是源码
  字面量，args/env 改不了；`net.allow_via_env_proxy("host")` 是源码
  显式把代理选择委托给环境运营方，只读固定变量名（https 目标：
  `https_proxy`/`HTTPS_PROXY`/`all_proxy`/`ALL_PROXY`；http 目标：
  `http_proxy`/`all_proxy`/`ALL_PROXY`——大写 `HTTP_PROXY` 按 httpoxy
  惯例忽略；首个已设置者胜，空值也算已设置）。env 代理未设置或
  形式非法 → Err `E_NET_001` **fail-closed，绝不回退直连**；字面量
  代理形式非法 → `E_CAP_001`。代理 URL 形式严格：只许 http/https
  scheme（无 socks）、可带 userinfo 凭据、`host[:port]`、路径只许
  `/`、无 query/fragment/空白控制字节。代理 URL 永不出现在诊断里
  （scope 展示只有 host 部分，凭据不进日志）。
  逐跳不变的硬化（重定向每一跳同样）：scheme 只许 http/https、
  目标 userinfo 拒绝、目标 host 必须在声明 scope 内、请求头校验、
  `net_bytes`/`@limit` 计量；TLS 经 CONNECT 隧道由 curl 按**目标
  hostname** 校验证书与 SNI（代理的 CONNECT 响应头被
  `--suppress-connect-headers` 挡在 `Response.headers` 之外）。
  `NO_PROXY` 在代理模式被忽略（`--noproxy ""`），环境不能把声明
  代理的请求绕开代理；curl 子进程 env 清除代理变量与 CA 覆盖变量
  （`CURL_CA_BUNDLE`/`CURL_CA_PATH`/`SSL_CERT_FILE`/`SSL_CERT_DIR`/
  `CURL_HOME`），显式 argv 是唯一代理配置，环境不能在声明能力背后
  弱化 TLS 校验。`narrow` 只收窄 host scope、原样保留声明的出口
  形态，收窄值改不了代理。
  唯一跳过的是本地 DNS 私网检查与 `--resolve` 固定，理由：代理模式
  下目标名由**代理**解析，本地答案（fake-IP 沙箱里是合成的）证明
  不了代理实际连到哪里。信任边界因此转移：代理运营方被信任负责
  目标解析与路由——恶意/被攻陷的代理可把声明 host 解析到内网地址、
  看见明文 http 全部内容与 https 的 CONNECT 元数据；但没有系统
  信任的 CA 就伪造不了源站 TLS。声明 via-proxy 就是在 program 块
  里声明这份信任，审计可见；scope 仍逐跳限定可请求的 hostname。
- **net 会话：重试/退避/限速（第 7 轮）**：语言无闭包，重试不能包任意
  操作，故策略挂在 net 能力句柄上。`open_session(min_interval_ms,
  max_attempts, base_delay_ms, max_delay_ms, deadline_ms)` 参数在开
  会话时校验（`min_interval_ms` [0,3600000]、`max_attempts` [1,100]、
  `base_delay_ms` [0,60000]、`max_delay_ms` [base,3600000]、
  `deadline_ms` [0,86400000]，0 = 无 deadline），非法 Err `E_NET_002`
  且不发请求。`session.get/request` 与 one-shot 版同语义（scope/DNS/
  代理/重定向逐跳复查不变），外加：①**限速**——相邻请求**开始**时刻
  至少间隔 `min_interval_ms`（跨调用、跨分页页、含重试 attempt）；
  ②**重试**——传输失败（`E_NET_001`）或状态 408/429/500/502/503/504
  时重试，至多 `max_attempts` 次总 attempt；退避 `base*2^(attempt-1)`
  封顶 `max_delay_ms`，等抖动（实际延迟在 [封顶/2, 封顶] 均匀取，
  抖动源是运行时 PRNG、归 `net` 效应）；`Retry-After`（整数秒形式）
  抬高延迟但仍封顶 `max_delay_ms`（HTTP-date 形式忽略）；请求头/
  method 非法在首次 attempt 前拒绝、不重试；`E_CAP_001` 不重试。
  ③**预算扣减**——每次 attempt 各扣一次 `net @limit`、响应 body 计
  `net_bytes`，与 one-shot 完全同口径；`deadline_ms` 是单次操作
  （一次 get/request、分页的一页）的墙钟预算，约束等待与 attempt
  开始时刻（attempt 可在 deadline 后结束，受 curl 10 秒超时约束；
  睡眠不计 `cpu_ms`）。超 `deadline/@limit/net_bytes` 任一即
  Err `E_BUDGET`（`expected` 为上限描述）并立即停止，**不重试、
  不静默截断**；attempt 用尽则返回最后一次结果（Response 或 Err）
  供调用方检查。重试会重放请求：非幂等 method 是否可重放由调用方
  负责（`session.request` 不替你判断）。会话不持有连接（每次
  attempt 仍是独立 curl 子进程），`close` 只是状态关闭。
- **分页迭代 Pager（第 7 轮）**：从 session 打开，逐页经 session
  抓取（限速/重试/deadline 按页适用），模板 host 在 open 时先按
  scope 校验（越界 `E_CAP_001`）、每页每跳再复查。
  **游标形态**：`url_template` 须含 `{cursor}`（全部替换，游标值
  百分号编码），首游标 `initial_cursor`；每页 body 须是 JSON，
  `cursor_field` 是点分字段路径（如 `"next_cursor"`、`"meta.next"`），
  值 Str 或 Int 为下一游标，缺失/null/`""` 表示结束（该页仍返回，
  下一次 `next_page` 得 `none()`）。
  **页码形态**：模板须含 `{page}`，从 `start_page` 递增；
  `items_field` 点分路径指向 items 数组（`"."` = body 本身是数组），
  空数组表示结束且**该空页不返回**（直接 `none()`）；字段缺失/
  非数组为 Err `E_NET_003`（不把配置错误读成结束）。
  两形态共同的防无限循环：`max_pages` [1,10000] 与 `max_bytes`
  （每 pager body 字节预算，0 = 只受程序 `net_bytes` 约束）是预算——
  服务器表示还有更多页却超 `max_pages`、或累计 body 超 `max_bytes`
  时 Err `E_BUDGET` 且该页不交付（截断永不静默）；下一游标与已用
  游标重复为环路，当前页先交付、下一次 `next_page` Err
  `E_NET_003` 拒绝再抓；页状态非 2xx（重试后）或 body 非 JSON 为
  Err `E_NET_003` 且 pager 进入失败态（后续 `next_page` 同样 Err，
  重开 pager 才能重来）。`next_page` 每次调用扣一次 `net @limit`
  （重试的额外 attempt 再各扣一次）。取页用
  `option.is_none(page)` 判结束、`option.unwrap(page)` 取 Response。
- `io.write` 作用域是文件路径：进程内首次写截断、后续追加；跨运行追加用 `append`（永不截断）。打印到终端用
  `io.write("/dev/stdout")` 能力（见 examples/hello.mou）。`io.read` 读整个文件。
- `io.read_dir("dir")` / `io.write_dir("dir")`（M5）：作用域是目录，每次调用传相对路径。
  运行时逐次复查：绝对路径、空路径、含 NUL、`..` 逃出目录一律 Err `E_CAP_001` 且不开文件；
  目标（读）或父目录（写）存在时再做 realpath 包含检查，目录内符号链接指到外面同样拦截。
  树内 `a/../b.txt` 合法。写语义同 io.write（首次截断、后续追加，按解析后完整路径计）。
  编译器自举用法：`io.read_dir("src")` 读多文件源码、`io.write_dir("build")` 写生成代码。
  旧单文件作用域不变。列目录用 `list_dir`（M8，见能力方法），同样受作用域复查。
  递归列目录用 `walk`（第 8 轮）：起始路径包含复查同 `list_dir` 并对打开的 fd
  复查 realpath，下钻 `openat(O_NOFOLLOW)`、符号链接只列不跟，深度是搜索界、
  条数是预算（超限 `E_BUDGET` 无部分列表）。
  第 6 轮收紧：目录写（`write/append/open_writer/open_appender`）末段是符号链接时，
  其目标 realpath 必须在作用域内，否则 `E_CAP_001`（此前只查父目录、fopen 跟随
  末段链接可写出作用域，已修复）；`rename/remove` 作用于链接本身不变。
- **流式句柄（第 6 轮）**：`IoRead.open_reader()` / `IoReadDir.open_reader(rel)`
  → `Result<Reader, Err>`（效应 `io.read`，开句柄时按声明 scope 复查，同 one-shot）。
  `Reader.next_line()`→`Result<Option<Str>, Err>`：去 `\n` 与前导 `\r`（CRLF），
  末行无换行也返回，空行返回 `some("")`，读完返回 `none()` 且可重复。
  `Reader.read_chunk(max)`→`Result<Option<Str>, Err>`：**精确填充**——阻塞读满
  max 字节才返回（EOF 前不足 max 返回已有字节，EOF 且零字节返回 `none()`；
  max≤0 报 `E_IO_002`，clamp 64MiB）；与 `next_line` 共享位置可混用。已知长度
  的帧体（Content-Length）用它。
  `Reader.read_some(max)`→`Result<Option<Str>, Err>`（v1.15）：**不精确填充**——
  至多一次底层 `read()`，有多少返回多少（管道里已有字节立即返回，不等填满）；
  reader 内已有缓冲字节（`next_line` 预读）时先返回至多 max 的缓冲内容、不做
  syscall；EOF 返回 `none()`，max≤0 报 `E_IO_002`，clamp 64MiB，借用寿命与
  mode 规则同 `read_chunk`。流式协议头、交互式管道用它。
  `Reader.next_lines(max)`→`Result<List<Str>, Err>`：至多 max 行（max≤0 报
  `E_IO_002`，clamp 8192），EOF 返回空表——长批处理入口，稳态 O(chunk)。
  一个 reader 只用一种模式：`next_lines` 与 `next_line/read_chunk/read_some`
  混用报 `E_IO_002`。
  **借用寿命（唯一故意的值语义例外）**：`next_line/read_chunk/read_some` 返回的 Str 与
  `next_lines` 的表及其行都是指向 reader 复用缓冲的视图，有效期到同一 reader
  下一次读或 `close`；其 slice 同寿命。保留用 `str.copy`/`str.intern`；
  `bump_in_place/put_in_place` 新键自动拷贝 key。长行缓冲无界增长（mem 预算计峰值）。
  `Reader.close()`→`Result<Unit, Err>` 幂等，close 后读报 `E_IO_002`，缓冲归还复用。
- **流式写（第 6 轮）**：`IoWrite.open_writer()/open_appender()`、
  `IoWriteDir.open_writer(rel)/open_appender(rel)`→`Result<Writer, Err>`
  （效应 `io.write`，scope 复查同 one-shot 写，含末段符号链接收紧）。
  `open_writer` 立即截断（崩溃留部分文件——要原子用下面），`open_appender` 追加。
  `Writer.write(s)` 64KB 缓冲、`Writer.write_lines(lines: List<Str>)` 逐行加 `\n`
  直写（借用 chunk 可直接喂，流式变换零逐行分配）、`Writer.close()` 刷盘并检查
  返回值、幂等；close 后写报 `E_IO_002`。EPIPE 返回 Err 不杀进程。
- **原子写（第 6 轮）**：`IoWrite.write_atomic(s)` / `IoWriteDir.write_atomic(rel, s)`
  一次性；或 `open_atomic([rel])`→`Result<AtomicWriter, Err>` 后
  `write/write_lines`、`commit()`、`abort()`。临时文件在同目录
  `.<basename>.mou-tmp-<pid>-<counter>`（O_EXCL、0600，目标存在则复制其 mode，
  否则 0644）；`commit` = flush+fsync 临时文件+rename+fsync 父目录，
  `abort` = 关+删临时；两者幂等，commit/abort 后写报 `E_IO_002`。
  未 commit 就退出（正常/Err/panic/`sys.exit`）自动 abort；SIGKILL 可能留孤儿
  临时文件，但目标永不部分。rename 替换末段符号链接本身、永不跟随其目标；
  所有权/xattr 不保留。
- **文件锁（第 6 轮）**：`IoWrite.lock()/try_lock()`（锁 scope 文件本身）、
  `IoWriteDir.lock(rel)/try_lock(rel)`→`Result<Lock, Err>` /
  `Result<Option<Lock>, Err>`（效应 `io.write`）。flock 排他语义：`lock` 阻塞等，
  `try_lock` 被占返回 `none()`；`Lock.release()` 幂等，进程死亡自动释放。
  锁文件 O_RDWR|O_CREAT|O_NOFOLLOW，末段符号链接拒绝 `E_CAP_001`；
  release 后锁文件保留不删（删锁文件有竞态）。同进程二次 lock 同一文件经不同
  打开描述冲突：`try_lock` 返回 `none()`，阻塞版自死锁——别在已持锁时再 `lock`。
  典型多进程形态：`lock` → 读 → `write_atomic` → `release`。
- **句柄退出清理（第 6 轮）**：正常返回、Err 返回、panic、契约 panic、`sys.exit`
  时统一清理：reader/lock 关闭、plain writer flush+close、未 commit 的
  AtomicWriter abort。句柄不可伪造（注册表成员校验），fork 子进程不清理父句柄。
- `json.int/str/float/bool` 是最小键查找解析：键缺失 E_JSON_001，类型不符 E_JSON_002；
  树形数据用 `json.parse` 一组（M8，见内置模块）。
- 预算强制与 `@limit` 扣费见上文；契约运行时检查见「契约」节。
- 递归深度上限 8192 层函数激活（main 算 1 层），超限 `E_STACK_001`
  结构化 panic 退出 3，不段错误。
- `proc.run(argv)`：命令就是能力作用域本身，不经 shell，fork/execvp，
  argv[0] 为作用域、其后为传入列表。作用域只接受两种形式：裸命令名
  （`[A-Za-z0-9._-]+`，非 `.`/`..`，由 execvp 按 PATH 解析）或绝对路径
  （同字符集分量、无 `..` 分量）；相对路径（`./echo`）、空白、shell
  元字符一律运行时 `E_CAP_001`，不 fork。参数含 NUL 报 E_PROC_001。
  正常退出（含非零码）返回 Ok(ProcResult)，非零码不是 Err，由调用方查
  `exit_code`；无法 exec、被信号杀、120 秒超时、stdout/stderr 任一超过
  16 MiB 返回 Err E_PROC_001（输出不截断，整次失败）。
  stdin（第 3 轮）：`run` 的子进程 stdin 是 /dev/null，**不继承**
  父进程 stdin（环境权威不外泄、批处理不挂起）；喂数据用
  `run_with(argv, stdin, env, cwd)` 显式 pipe（与 stdout/stderr
  交织读写防死锁，子进程早退 EPIPE 不杀父进程）。env 为
  `"K=V"` 列表叠加继承环境（键须 `[A-Za-z_][A-Za-z0-9_]*`）；
  **拒绝 `PATH` 与 `LD_`/`DYLD_` 键**（E_CAP_001）——PATH 会
  重定向裸命令解析、loader 变量会向声明命令注入代码，二者都
  超出声明作用域；其余键是给声明命令本身的配置。带 env 叠加时
  裸命令名按**继承的** PATH 显式解析。cwd `""` 继承当前目录，
  否则须为已存在目录（fork 前检查，E_PROC_001）；cwd 不扩大
  权威（argv 本可给任意路径）。超时仍 120 秒不可调、无并行。
- `args.list()` 返回 argv[1..] 的 `List<Str>`；argv 只经 Args 能力可达。
- 内存回收（v1.4）：块式 arena（4MiB 块 bump 分配）+ 保守式
  mark-sweep GC，死分配 size-class 复用、整块死亡归还 OS；
  运行时内部 scratch 缓冲走同一 free list。`mem_mb` 计 arena
  驻留（复用不重复计数、归还扣减），按峰值活集估，见「预算
  强制」节。保守扫描的假阳性只保留不误放；活集本身大的程序
  （如编译器自编译）回收有时间代价，数据见 BENCH.md v1.4 节。
- **asm 后端值表示（M8）**：运行时装箱模型 `MouVal` 缩为 40 字节
  （tag+union payload），复杂值占 48 字节栈槽、按指针传参；
  Int/Float/Bool 局部/参数拆箱为 8 字节槽，算术与比较、短路逻辑、
  控制流直接汇编（Float 走 xmm 寄存器），复杂操作（容器、Result/Option
  构造、能力、json）调用运行时 `mou_asm_*` 辅助函数。结构体字段紧凑
  布局（标量字段 8 字节）+ rodata 描述符深相等。求值顺序左到右
  （C 后端的实参求值顺序由 cc 决定、未规定；不要依赖副作用顺序）。
- **二进制瘦身（M8）**：两后端链接均 `--gc-sections` + strip；
  任务二进制实测 27–60KB（见 BENCH.md M8 节）。
- **mem 预算计量两后端可差**：`mem_mb` 计 arena 驻留（GC 后峰值）；asm 后端
  的装箱分配次数/大小与 C 后端不完全相同（如 Result/Option 构造在
  asm 后端有一次堆装箱），所以恰好卡在边界的程序超限时点可能不同。
  cpu/net_bytes/@limit 计量两后端一致。

## 已知边界（v1.0）

无 match/if-let（Option 取值靠 `option.or`、存在性靠 `option.is_some/is_none`，
Result 检查靠 `result.is_ok` + `?`、Err 读取靠 `result.error`、容错默认值靠
`result.or`）；字段/索引不可赋值
（容器更新靠 push/put 返回新表头赋值回去，结构体里的 List 字段不能
原地追加——AST 类结构用下标/表头线程化设计）；
v1.0 仅 Linux x86-64（两后端均是；ARM64 C 后端未验证，
不承诺可用，asm 后端无 ARM64 版），
运行时仍是 cc 预编译的 bootstrap 对象（生成代码不依赖 cc，运行时
对象由 `make runtime` 产出一次、或随 `make dist` 发布包分发；
C 后端同样链该预编译对象）；
asm 后端栈帧仍比 C 后端大（复杂值 48 字节槽），局部变量很多的函数
深递归可能在触到 8192 层深度上限前先耗尽系统栈；
`err(e)` 的成功类型靠上下文匹配；深相等递归深度随嵌套深度（极深嵌套可能爆栈）；
cpu/mem 预算不含子进程（curl/proc 由各自超时/输出上限约束）；
未声明 budget 字段无上限（写程序时应显式声明）；
流式借用视图寿命靠文档约束、无编译期检查（保留借用行须 str.copy）；
next_line 逐行装箱分配仍在（长批处理用 next_lines）；re.captures
逐行仍贵（捕获表每行分配，1M 行实测见 BENCH 第 6 轮节）；
文件锁是 flock 咨询锁（不配合的进程可绕过），无超时/公平性保证；
原子写不保留所有权/xattr，SIGKILL 可留孤儿临时文件。
net 代理出口（第 5 轮已补，见运行时行为）：只支持 http/https
代理（无 socks/PAC/代理链），代理认证只靠 URL userinfo（Basic/
curl 默认协商），无客户端证书/mTLS；代理模式下目标解析信任
代理运营方（边界见上）。net 会话无连接复用（每 attempt 独立
curl 子进程）、无并发请求；分页只认 JSON body 的游标/items
字段（Link 头形态未做，游标在响应头里的 API 需手写循环 +
session.get）；Retry-After 只认整数秒。time 只有 UTC 与固定偏移，无时区库/
夏令时。Unicode 是码点层（char_len/char_slice），无 grapheme
合并、无大小写折叠 beyond ASCII（lower/upper 仍 ASCII）。
