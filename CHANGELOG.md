# Changelog

Moulang 的里程碑与版本记录。设计决议与验收细节见 DESIGN.md，
性能数据见 BENCH.md（随版快照：v1.0.0 对应 BENCH.md 的 M9
全量复测数据；v1.2.0 对应第 6 轮流式复测与场景矩阵复测，
均为 2026-12-20）。

## v1.15.0 — 2027-01-02（摩擦清仓：result.or / str.rfind / read_some / 诊断收窄）

每日进化第十三期，清掉 v1.9 前后记下的四处摩擦（DESIGN
v1.9 节真用记录）。`result.or(r, fallback)`→T：Ok 取值、
Err 取 fallback（总是求值，与 option.or 对称，fallback
类型须与 Ok 一致），容错默认值不再先 is_ok 分支再 `?`。
`str.rfind(haystack, needle, start)`→Int：>= start 的最后
一次出现（字节偏移，start clamp [0, len]，空 needle 返回
len，needle 过长 -1）。`Reader.read_some(max)`→
Result<Option<Str>, Err>：不精确填充，至多一次底层
read()，缓冲字节优先、管道有多少返回多少（read_chunk
精确填充不变，SPEC 已把「至多 max」的含糊表述改准）；
借用寿命、mode 规则、E_IO_002、64MiB clamp 同 read_chunk。
未知模块成员诊断收窄：模块名已知时 fix_hint 只列该模块
成员（如 `str: find/rfind/...`）、candidates 只从该模块
挑；模块名未知保持现状。LSP completion 成员表同步新成员，
bootstrap 不动（selfhost 源码因此仍不用新 API）。

证据：tests/m21_friction.mou + run_m21.sh 新增 7 项（双
后端自检、管道 read_some 不阻塞 vs read_chunk 阻塞对照、
诊断收窄与 result.or arity/type）、err_result_or_type
负例、LSP result 成员补全 1 项，LSP 套件 122 PASS；
make test 全绿（768 PASS），make selfhost A==B 301/0。
输项：LSP header 仍逐字节读（selfhost 不能用 read_some，
bootstrap 种子未更新）；裸 err()/none() 无上下文时 or
返回类型未知（option.or 既有同病）；rfind 逐字节反向
扫描无 memrchr 优化。

## v1.14.0 — 2027-01-01（LSP 跨文件 references + rename）

每日进化第十二期，执行 v1.12 留的 LSP 输项。`mouc lsp`
在 initialize 给出工作区根（rootUri，或
workspaceFolders[0].uri，无则 rootPath）时，顶层
fn/struct/program 的 references 列出声明文件与所有
import 它（含传递）的文件中的使用处，rename 一次改掉
声明与全部文件的使用处（WorkspaceEdit 按 uri 分组），
prepareRename 对 import 声明的符号不再回 null。判定以
「声明文件 + 名字」为身份：局部遮蔽、同名自声明、未
import 声明文件的同名使用都不误报；打开的未保存文档
优先于磁盘版。扫描有界（至多 512 文件、单文件 1 MiB、
合计 16 MiB、深度 16），跳过 vendor/、隐藏目录与符号
链接，语法坏文件跳过；无根时退回 v1.12 当前文档行为，
局部符号始终只当前文档。权限面不扩（只走已有
io.read_dir("/")），语言面/语义/诊断/CLI 零变化、
bootstrap 不动。

证据：tests/run_lsp.py 新增 22 项（多 importer 与传递
import、遮蔽、未保存/未落盘文档、声明移位、无根退回、
workspaceFolders/rootPath、vendor/隐藏/符号链接/坏文件
不计入、应用 edits 后零诊断），LSP 套件 121 PASS；
make test 全绿（749 PASS），make selfhost A==B 292/0。
输项：超界与 vendor/隐藏/符号链接拼写的使用处可能漏；
只认第一个 workspace folder、根变化不跟随；不 import
声明文件的使用处不计；无语义冲突检测；每次请求重
扫描无缓存。

## v1.13.0 — 2026-12-31（git 依赖）

每日进化第十一期，执行包管理下一步（v1.7 路径依赖之后）。
`mou.json` 新增 git 依赖：`{"git": "https://host/libx.git",
"rev": "<40 位 commit>"}`，可选 `"subdir"` 选源内子目录
（路径依赖亦可）。规则钉死：URL 只许 https:// 与 file:///
（拒 userinfo，凭证不进 manifest 与锁；ssh/ext::/git:// 等
传输在 git 运行前以 E_VENDOR_001 拒绝）；rev 必须是完整
commit 哈希，分支/标签拒绝。同步克隆到
`vendor/.git-tmp-<name>`、detached checkout 并核对 HEAD 等于
pin、按路径依赖同规则拷贝（非 .mou 与 `.git/` 内文件不拷、
符号链接 .mou 拒绝）、删临时克隆；锁 source 记
`git+<url>#<rev>`，有 subdir 另记字段。git 以中和配置运行
（无用户/系统 config、hooks 禁用、只许 https/file 传输、
不交互提示），manifest 不能重定向抓取或借 git 执行代码；
mouc 新增 `git: proc.allow("git")` 能力、只有 vendor 命令
运行它。失败留下的临时克隆下次运行先清理，被换成符号链接
则拒绝删除（E_VENDOR_002）。`--check` 不需要源码在场、也
不需要 git。语言面/语义/诊断/CLI 零变化、bootstrap 不动。

证据：tests/run_vendor.sh 新增 22 项（file:// 离线仓：
pin 旧 commit 内容、re-pin 跟随、subdir、锁 source、check
无需源码、ext::/userinfo/分支名/无 rev/path+git 同现/
subdir 逃逸均 E_VENDOR_001、仓库不存在/坏 rev
E_VENDOR_002、失败后恢复、临时路径符号链接拒绝且目标
完好、仓内符号链接 .mou 拒绝），vendor 套件 41 PASS；
make test 全绿（727 PASS），make selfhost A==B 292/0。
输项：全量克隆（无 shallow/partial，rev 不在默认分支也
可达靠全量历史）；只 https/file，私有仓靠 https 凭证助手
不可用（userinfo 被拒）；无版本解析/注册中心，升级靠手改
rev 后看锁 diff；失败留临时克隆到下次运行。

## v1.12.0 — 2026-12-30（LSP rename）

每日进化第十期，执行 v1.11 留的 LSP 输项。`mouc lsp` 新增
textDocument/prepareRename 与 textDocument/rename，
capabilities 声明 renameProvider {prepareProvider: true}。
prepareRename 在可重命名符号（同文件 fn/struct/program、
局部 param/let/mut/for，含从使用处触发）上返回
{range, placeholder}；rename 返回 WorkspaceEdit，edits
覆盖当前文档内全部出现处（声明+使用），判定同一符号与
references 共用 ls_occurrences 扫描（遮蔽不串，含
f-string 插值、record update ..base，caps 参数这类上下文
关键字名亦可改且不误改 program 的 caps 段；references
同类名字此前回空数组的缺口顺带修好）。声明在 import
文件中的符号不可 rename（跨文件不做），与字段/方法名、
字符串/注释内、关键字、未知、未打开、语法无效一样回
null。newName 须为合法标识符且非关键字、struct 新名须
大写开头，非法回 -32602 不产生 edit。权限面不扩、
语言面/语义/诊断/CLI 零变化、bootstrap 不动。

证据：tests/run_lsp.py 新增 21 项（capability、prepare
三形、fn/struct/局部/param/for/program/caps 出现处精确、
遮蔽不串、应用 edits 后零诊断、null 情形、非法/关键字/
struct 小写新名 -32602），LSP 套件 99 PASS；make test
全绿（705 PASS），make selfhost A==B
292/0。输项：rename 只当前文档、无 workspace
索引；import 符号不可 rename；无语义冲突检测（改到
同作用域已有名 edit 照常返回，可能重复声明或捕获）。

## v1.11.0 — 2026-12-29（LSP completion + references）

每日进化第九期，执行 v1.10 留的 LSP 输项。`mouc lsp` 新增
textDocument/completion 与 textDocument/references，
capabilities 声明 completionProvider（triggerCharacters
["."]）与 referencesProvider。completion 候选来自光标处
作用域内局部（复用 hover 的作用域行走，遮蔽与可见性与
语言一致）、同文件与 import（含传递）顶层 fn/struct/
program、stdlib 模块名、内置构造器/类型、关键字，服务端
按前缀过滤、同名去重，detail 给声明原文（不编造推断
类型）；「模块名.」后只补该模块成员，成员表与 sema
sm_check_module_call 分发表逐项一致（16 模块 122 成员）。
打字中文档语法无效时退化为 token 扫描（顶层声明名 +
模块/内置/关键字，模块成员照常），字符串/注释内、数字
后、字段位置、未打开文档回空数组。references 用与
hover/definition 相同的解析逐个复核当前文档同名
标识符，遮蔽不串、字段/方法/字符串/注释不算；
includeDeclaration=true 时含声明处，import 符号含跨文件
声明 Location。权限面不扩、语言面/语义/诊断/CLI 零
变化、bootstrap 不动。

证据：tests/run_lsp.py 新增 25 项（补全来源/遮蔽/模块
成员含语法无效状态/退化、references 遮蔽与 import 与
includeDeclaration、空数组情形），LSP 套件 78 PASS；
make test 全绿（684 PASS），make selfhost A==B 292/0。
输项：无 rename；references 只当前文档；completion 无
字段/方法补全与推断类型，语法无效时无局部/import
候选。

## v1.10.0 — 2026-12-28（LSP hover + go-to-definition）

每日进化第八期，执行 v1.6 留的 LSP 输项。`mouc lsp` 新增
textDocument/hover 与 textDocument/definition，capabilities
声明 hoverProvider/definitionProvider。解析为 AST + token
扫描（selfhost/lsp.mou）：光标 token 按 AST 节点位置分类
（声明处/类型名/struct 字面量/标识符使用；字段、方法、
effect 名、字符串与注释内一律不误报），标识符使用走
作用域行走（参数、let/mut/for 按序、内层遮蔽外层，let
初始化器与 for iterable 看外层同名），顶层 fn/struct
同文件先行、再走 loader 合并声明表解析 import（含传递
import）并返回该文件 URI。hover 给声明原文：fn 头含
effects/requires/ensures、struct/program 整块、param/
let/mut 的写明类型标注、for 变量；definition 返回单个
Location。未知符号/非标识符/未打开文档/语法无效文档
都回 null。位置换算与诊断一致（UTF-16 ↔ 字节列）。
权限面不扩（import 读走既有 io.read_dir("/")）、语言面/
语义/诊断/CLI 零变化、bootstrap 不动。

证据：tests/run_lsp.py 新增 25 项（签名/同文件与跨文件
definition/遮蔽/中文行/null 情形），LSP 套件 53 PASS；
make test 全绿（659 PASS），make selfhost A==B 292/0。
输项：无 completion/references；字段/方法/模块函数为
null；无标注局部不显示推断类型；import 按磁盘文本解析。

## v1.9.0 — 2026-12-27（moufmt 结构重排）

每日进化第七期，执行 v1.5/v1.8 既定方向（fmt 结构重排）。
`mouc fmt` 从 token 流间距重排升级为结构重排：语句块
（fn 函数体、if/else/while/for 的体）顶层含 ≥2 条语句、
或含一条带块的嵌套语句时强制展开——`{` 行尾、每条语句
各自一行、`}` 独占一行，`} else {` 同行，嵌套递归；
顶层多个声明挤在一行时各另起一行。单语句块可保持内联
（仓库惯例 `if cond { return x }` 不动）；struct 声明/
字面量、record update、program/budget/caps 块不展开；
只展开挤压、永不合并作者断行。实现为 token 层递归扫描
镜像 parser 上下文分类 brace 与语句边界，只记录强制断行
位置，token 序列逐字等价仍由构造保证；附带修 `{ // 注释`
后内层缩进少一级的 fm_indents bug。LSP formatting 复用
fmt 核心自动获得新行为。语言面/语义/诊断/权限面零变化。
验收：fmt 套件 145 PASS（119 语料幂等/token/AST 等价 +
7 CLI + 19 结构用例），dogfood 全仓 fmt -w 改动 4 文件
+207/-119 行后 --check 干净，make test 全绿（634 PASS），
make selfhost A==B 292/0 逐字节一致。输项：单语句块仍可
挤一行（惯例保留）；长单语句靠 80 列折行；语言无 else-if
语法，`} else if {` 规则无适用输入。

## v1.8.0 — 2026-12-26（分代回收：generational GC）

每日进化第六期，执行 v1.4/v1.7 既定方向（增量/分代回收治
自编译时间）。运行时 GC 分代：新分配为 young（free-list
复用亦然），minor 回收只标记 young 代、幸存者晋升 old、
old 代假定存活不标记不 sweep；major 为 v1.4 全量 mark-sweep，
晋升量超 max(16MiB, old-live/2) 或 mem_mb 压力下 minor 不够
时触发，整块死亡归还只在 major。minor 触发为 young 分配量
超自适应上限（max(8MiB, young-live/2, old-live/4)，封顶
64MiB）。老→young 边全审计：remembered set 写屏障覆盖
map treap 节点（path copy / put_in_place / bump_in_place /
旋转）、list items、intern 表槽插入与 rehash 链改写、json
树、map keys/values、regex AST、proc argv/envp、net pager
seen 数组、asm map put_in_place/bump_in_place 复用旧 header
box 原地写 root；deferred 注册表（含运行中 check 的 entries
缓冲）/ limit frames / io-net handle 注册表每轮显式扫描；
仅栈/寄存器可达的 young 幸存者不晋升（root-held），覆盖
生成代码构造窗口（C 后端 _bs/_dc 逐字段填充）。语义不变：
mem_mb 口径（arena 驻留）、诊断、错误码、权限面、语言面
零变化；宿主逃生口不变，MOU_GC_THRESHOLD_KB 改钉 minor
上限（仍强制频繁回收），MOU_GC_STATS 保留原字段并扩展
kind/promoted/old（minor 的 live 为 young 活集，major 为
总活集；threshold 为 minor 上限）。

证据：新增 tests/m20_gc_generational.mou（老容器晋升后
put_in_place/bump_in_place/push/intern/json/reader handle/
slice 视图塞 young 值，同尺寸 churn 覆写验证，双后端
plain + MOU_GC_THRESHOLD_KB=64 全过；临时禁用写屏障时
asm 钉阈值崩溃，证明真压到 remembered set）。自编译
（asm 后端编 selfhost/main.mou，同机 3 轮中位）：GC 开
2.35s / 峰值 RSS 约 249MiB（v1.7 约 2.7–3.0s / 约
318MiB），GC 关 1.42s / 359MiB；回收 22 minor + 4 major
（v1.7 为 9 次全量，活集涨到约 190MiB）。make test 全绿
（617 PASS）、make selfhost A==B 292/0。输项如实：GC 开
仍比关慢约 65%（活集大且大半晋升，minor 仍要标记幸存者
+ 根扫描）；old 垃圾只在 major 回收，驻留峰值高于纯
minor 理想值。平台仍仅 Linux x86-64，1.0 兼容承诺内。

## v1.7.0 — 2026-12-25（包管理第一步：vendoring + 哈希锁）

每日进化第五期，工具链路线项，执行 M8 既定决议（先
vendoring + 内容哈希锁定，不做注册中心）。新增
`mouc vendor [--check]`（selfhost/vendor.mou，Moulang 写，
bootstrap 存档无此命令）：项目根 `mou.json` 声明路径依赖
`{"dependencies": {"libx": {"path": "../libx"}}}`，sync 把
每个依赖的全部 `.mou` 按相对布局原子拷进 `vendor/<name>/`
并写确定性 `mou.lock.json`（每包 source + 每文件 sha256）；
重跑同步变更、删 stale、按旧锁清掉已删依赖的目录。
`--check` 验 vendor 树与锁、manifest 与锁一致（逐条
E_VENDOR_003、退出 1），不要求依赖源码在场。拷入后用既有
import 引用 `import "vendor/<name>/..."`。新错误码
E_VENDOR_001/002/003（只增不改义）。权限面不变：源经
io.read_dir("/") 读、写经 io.write_dir(".") 逐调用复查，
符号链接 .mou 拒绝。无版本解析/传递依赖/网络抓取（扩
proc/net 能力需单独场景证明）。

证据：tests/run_vendor.sh 19 PASS（拷贝/锁哈希/幂等/
vendored import 真跑/篡改多余缺失/stale 与删依赖清理/
源不在场 check/错误码/usage），make test 全绿，
make selfhost A==B 289/0。平台仍仅 Linux x86-64，
1.0 兼容承诺内。

## v1.6.0 — 2026-12-24（极简 LSP）

每日进化第四期，工具链路线项。新增 `mouc lsp`：stdio
上的 Language Server（JSON-RPC，Content-Length 分帧），
用 Moulang 自己写（selfhost/lsp.mou，同 fmt 先例；
bootstrap 存档无此命令，通用 usage 不动保 cli parity）。
全量同步、publishDiagnostics（真 lexer/parser/sema +
import 解析，主文档内存文本、import 读磁盘、约束同
CLI）、formatting（复用 fmt 核心）、documentSymbol
（顶层 program/struct/fn）；UTF-16 列换算含 astral；
import 文件诊断发布到其 URI 并在消失时清除；untitled
文档可查但 import 不解析（E_IMPORT_001）；畸形 JSON
回 -32700 继续服务，缺失/超大 Content-Length 回错后
退出 1。

核心架构改动：编译器诊断从致命退出改成可捕获的值。
cap=1 捕获模式值线程化贯穿 lexer（LXR.diags）/parser
（PS.diags，首错跳 EOF 防死循环）/loader（Err 携带编码
诊断）/sema（SS 累积 diags，保留前 20 条镜像 CLI 截止）
/fmt；cap=0 的 CLI 模式诊断 JSON、退出码、顺序逐字节
不变（make test/selfhost 既有断言为证）。无 setjmp、无
哨兵文件、无子进程重跑、无新能力面（stdin/stdout/源码
全走既有 caps，逐调用复查不变）；无新语法/错误码。

证据：tests/run_lsp.sh（python3 客户端驱动真实
./mouc lsp）进 make test，28 PASS——握手/capabilities、
好/语法错/语义错文档诊断、didChange 清除、import 与
中文路径、UTF-16 astral 列、formatting 幂等、符号、
未知方法、畸形 JSON 后存活、err 语料 36 文件全量过
捕获模式不挂、dogfood 打开 selfhost/main.mou 零诊断
18 符号、shutdown/exit 退出码、坏分帧退出。验收：
make test 573 PASS、make selfhost 613 PASS A/B
逐字节一致。输项：只全量同步、无 hover/completion/
definition、单线程顺序处理、会话上限 600s 进程 CPU
（budget 不动，空闲不计）；Reader.read_chunk 精确填充
语义迫使 header 逐字节读（无「有多少读多少」入口，
记为语言摩擦）。平台仍仅 Linux x86-64，1.0 兼容承诺内。

## v1.5.0 — 2026-12-23（moufmt 格式化）

每日进化第三期，工具链项。新增 `mouc fmt [--check]
[-w|--write] file...`（`-` 读 stdin）：token 流重排而非
AST 打印，注释与 f-string 插值逐字保留、只改 token 间
空白；格式化前过真 lexer/parser，语法无效以编译器自身
JSON 诊断拒绝，语义错误不挡。风格：2 空格缩进、续行
多一级、`} else {`、规范间距、空行至多一、超 80 列在
逗号/二元运算符后折行；作者断行其余保留（单行块不
展开、已折行不合并，如实记为限制）。写回走既有
io.write_dir(".") 能力并逐调用复查 containment，工作
目录树外拒绝（E_IO_001），不新增能力面。fmt 只进
selfhost，bootstrap 存档无此命令。

证据：tests/run_fmt.sh 进 make test，全仓 115 个 .mou
（107 个幂等 + token 序列等价 + AST 等价，8 个语法无效
被拒绝）+ CLI 行为共 122 PASS；全仓 dogfood 格式化
27 文件 +797/-658 行（净 +139，场景总行数仍 614）。
验收：make test 544 PASS、make selfhost 613 PASS A/B
逐字节一致。平台仍仅 Linux x86-64；1.0 兼容承诺内
（无新错误码，复用 E_IO_001/E_LEX_*/E_PARSE_*）。

## v1.4.0 — 2026-12-22（保守式 mark-sweep GC）

每日进化第二期，路线头号项内存回收。运行时新增保守式
mark-sweep GC：根为寄存器（setjmp）+ 栈 + 可写全局 +
malloc 注册表（deferred/limit），内部指针（str.slice 视图）
保活整分配，精确指针走起点哈希快路径；死分配进
size-class free list 复用（与 scratch 共用），整块死亡
归还 OS。触发：驻留越阈值（初始 8MiB，之后按活集增长）
或 bump 将超 mem_mb 时先回收再判。语言面零变化：无新
语法/错误码，权限模型不动；mem_mb 口径仍为 arena 驻留，
只是驻留随回收下降、预算改按峰值活集估（先前拟新增的
mem_peak_mb 因此不做，理由见 DESIGN.md v1.4 节）。宿主
逃生口 MOU_GC=off / MOU_GC_THRESHOLD_KB / MOU_GC_STATS；
ASan 构建自动关回收。

证据：30 万次 re.captures churn（累计约 190MiB 分配）
mem_mb 32 双后端通过，RSS 197→41–55MiB，时间与关 GC
同量级；自编译 RSS 283→221MiB（破 256MiB 目标），时间
1.26→2.22s（+76%，活集大时回收代价，如实记为输项）。
回归 tests/m18_gc_churn.mou 双后端 + 小阈值强压，活结构
（map/list/struct/slice 视图）穿过回收完整。验收：make
test 422 PASS、make selfhost 613 PASS A/B 逐字节一致。平台仍仅 Linux x86-64；1.0 兼容承诺内。

## v1.3.0 — 2026-12-21（字符串插值 + record update）

每日进化第一期，扩张路线近程头号项。新增字符串插值
`f"total={n} ok={flag}"`（`f` 与引号紧邻；`{expr}` 完整
表达式、可嵌套 f-string；只许标量 Int/Float/Bool/Str，
等价 `(expr).str` 拼接，lexer 层脱糖；`{{`/`}}` 字面
花括号；孤 `}`/空 `{}`/插值未闭合新错误码 `E_LEX_005`；
无格式规格）与 record update `{ ..s, warns: s.warns + 1 }`
（类型由基值决定、基值只求值一次、override 书写序；
未知字段 E_SEMA_006、重复 E_SEMA_008、基值非结构体
E_SEMA_010）。配套：`.str` 扩到 Str 恒等；结构体名为
`str`/`len` 的字段优先于内置成员（修复此前 struct str
字段在双后端误发整数转换的 bug）；非标量 `.str`/插值的
E_SEMA_006 fix_hint 明说标量限定。selfhost 与 bootstrap
双写镜像，诊断/AST/生成代码逐字节对等保持。

证据：`tests/m17_interp_update.mou` 双后端自检（基值
求值一次以标记行精确比对）+ 8 个 err 文件；9 场景报告
拼装改插值 621→614 行（2.07×→2.05×，同输出不变）；
bench logstats 改 record update 线程化，warn 改需求
diff +10/-3→+6/-2（对 Python 2.75×→2.0×，--quick
等价全过）。验收：make test 419 PASS、make selfhost
607 PASS A/B 逐字节一致、CI 绿（发布时确认）。
平台仍仅 Linux x86-64；1.0 兼容承诺内（新错误码只增）。

## v1.2.1 — 2026-12-21（PR #1 Tier 1 性能优化）

合并 NineStars-H 的 PR #1：runtime 正则引擎（元数据预计算、
稀疏活跃集、单遍 anchored search+captures、缓存）、
分配/Str/List/Map/IO/标准库快路径、selfhost 编译器
Map 化查找与批量 emit；附带可移植性/边界修复（去
__builtin_popcount/ctz、JSON 数值边界检查、-fwrapv
双后端一致、re 状态泄漏与 gen wrap 修复）。无新语言
特性、无错误码变化、权限面未削弱。合并后复测：1M 行
逐行 re.captures C 后端 2.6s/308MiB（v1.2.0 记
12.5s/375MiB asm 口径，时间现与 Python 同量级，内存
仍输）；自编译 1.14–1.21s/272MiB（此前 432MiB，
256MiB 目标仍未达）。验收：make test 382 PASS、
make selfhost 551 PASS A/B 逐字节一致、CI 绿。
数据见 BENCH.md「v1.2.1 复测」，评估见 DESIGN.md
「v1.2.1」。平台仍仅 Linux x86-64。

## v1.2.0 — 2026-12-20（通用性打磨第 1–8 轮）

v1.0.0 后八轮通用性打磨一次定版：原「未发布 1.1」（第
1–5 轮：场景矩阵、标准库大补 re/csv/html/json/time/str/
list、io rename/remove/append、net.request + 显式代理
出口、cap.narrow、for-in、proc.run_with）未单独发版，
内容全部并入本版，下方第 2–5 轮条目即其记录；第 6–8
轮（流式/原子写+锁、net 重试限速/分页、哈希编码/glob
递归）为本版新增主体。场景矩阵复测（同输入同输出对
Python）：原 8 场景 8/8 stdout 逐字一致、退出码一致，
行数 533 vs 250（2.13×，与第 3 轮定版数相同——第 6–8
轮补的是能力面而非场景行数）；含第 6 轮新增 stream_log
共 9 场景 9/9 一致，621 vs 300（2.07×）。验收：make
test 382 PASS / 0 FAIL、make selfhost 551 PASS A/B
逐字节一致、CI 绿。诚实评估（愿意/不愿意替代与仍输项）
见 DESIGN.md「v1.2.0 收尾评估」。平台仍仅 Linux
x86-64；1.0 兼容承诺内（新错误码只增、行为变更逐条
明示于各轮条目）。

第 8 轮：哈希/编码 + glob/目录递归。新增纯模块 `hash`
（`sha256/sha1/md5` 小写 hex 摘要、`hmac_sha256/hmac_sha1`
请求签名；md5/sha1 明示仅旧校验和/旧签名兼容）、`enc`
（`base64_encode/decode`、`base64_url_encode/decode`、
`hex_encode/decode`、`url_encode/decode`；解码严格——空白
不跳过、字母表不混用、padding 规范，违例新码 `E_ENC_001`
带字节偏移与 `expected`；url 编码 RFC 3986 分量形、空格
`%20`，解码 `+` 读作空格明示不对称；解码结果字节透明
可含 NUL，base64 形签名靠 hex_decode 组合）、`glob`
（`glob.match(pattern, path)`→`Result<Bool, Err>`：`*`/`?`/
`[...]` 不跨分量、`?` 与字符类按码点、`**` 整分量匹配
零到多分量，非法 pattern 新码 `E_GLOB_001`，DP 无回溯）。
新增 `IoReadDir.walk(rel, max_depth, max_entries)`：
递归列作用域相对路径（排序、文件/目录/链接都列），深度
[1, 64] 是搜索界、条数 [1, 1000000] 是预算（超限
`E_BUDGET` 无部分列表，参数越界新码 `E_IO_003`）；
符号链接只列不跟，起始路径词法+realpath 复查并对打开
的 fd 复查，下钻 `O_NOFOLLOW`。回归 `tests/m16_stdlib.mou`
（FIPS/RFC 已知向量、256 字节全值、严格解码负面、glob
语义表）+ `tests/run_m16.sh`（双后端、链接逃逸负面、
ASan 运行时、诊断形状），进 make test 与 selfhost
生成代码对照子集。

第 7 轮：net 重试/退避/限速 + 分页迭代。新增句柄类型
`NetSession/Pager`：`net.open_session(min_interval_ms,
max_attempts, base_delay_ms, max_delay_ms, deadline_ms)`
策略在开会话时校验（非法 `E_NET_002` fail-closed）；
`session.get/request` 限速（请求开始间隔）、指数退避+
等抖动、Retry-After（整数秒，封顶 max_delay）重试
（传输失败与 408/429/5xx 子集）；每次 attempt 各扣
`@limit` 与 `net_bytes`，deadline/@limit/net_bytes 超限
`E_BUDGET` 立即停止不重试，attempt 用尽返回最后结果。
`session.open_cursor_pager/open_page_pager` +
`pager.next_page()`：游标（模板 `{cursor}` 百分号编码、
点分 JSON 字段、Str/Int 游标）与页码（`{page}`、items
数组空页结束）两种形态；`max_pages/max_bytes` 预算超限
`E_BUDGET` 不静默截断，游标环路/非 2xx/页体形状不符
`E_NET_003`。配套 `clock.now_ms`（单调毫秒）/
`clock.sleep_ms`（真睡眠不烧 cpu_ms，越界 `E_TIME_002`）
与 `option.unwrap`（`Option<Response>` 等无 fallback
类型解包，none 时 panic `E_OPTION_001`）。新错误码
E_NET_002/E_NET_003/E_TIME_002/E_OPTION_001（加法，
1.0 兼容承诺内）。场景/回归 `tests/run_m15.sh` 本地
合成 flaky 服务（500/500/200、断连、Retry-After、
限速间隔实测）+ 三页游标/页码拼全 + 环路拒绝，双后端；
asm 后端 helper 调用扩到 5 个值参（第 5 参走栈）。

第 6 轮：流式读写 + 原子写/文件锁。

治最终评估的头号输项（长批处理大文件）。新增句柄类型
`Reader/Writer/AtomicWriter/Lock`：`open_reader` +
`next_line/read_chunk/next_lines`（借用视图，`str.copy` 保留；
`next_lines` chunk 稳态 O(chunk)）、`open_writer/open_appender`
+ `write/write_lines`、`write_atomic/open_atomic`
（同目录临时文件+fsync+rename，未 commit 退出自动 abort）、
`lock/try_lock`（flock 排他，末段符号链接拒绝）。配套分配
治理：slice/trim/char_slice/split/re 捕获视图化、
`map.put_in_place/bump_in_place` 原地计数（旧表头无效，别名
代价明示）、re 工作缓冲复用、re.replace 精确分配、句柄缓冲
close 归还。1M 行日志复测（同数据同输出）：整文件版
17.5s/2130MiB → 流式固定列版 asm 1.44s/24.1MiB、C
0.89s/12.3MiB，Python 2.85s/13.0MiB，mem_mb 16 通过；
逐行 `re.captures` 版仍输（12.5s/375MiB，捕获表逐行分配，
如实记 BENCH.md）。场景 `scenarios/stream_log.{mou,py}`，
回归 `tests/run_m14.sh`（双后端、崩溃四模式、多进程
lock+atomic 计数 4×25=100、符号链接负面、流式内存上限）。

行为变更明示：① `mem_mb` 计量口径改为 arena 驻留——scratch
复用不重复计数（程序值仍累计不回收）；② 目录写
（write/append/open_writer/open_appender）末段符号链接目标
必须在 scope 内，越界 `E_CAP_001`（修复此前 fopen 跟随末段
链接写出作用域的权限洞）；③ slice 等视图化与借用行寿命
（值语义不变，保留借用行须 `str.copy`）。

### 第 5 轮（原未发布 1.1，并入 v1.2.0，2026-12-20）

修第 4 轮 dogfood 暴露的最大缺口：net 在 fake-IP DNS + 代理
出口沙箱里整段不可用。新增显式代理能力（默认直连不变）：
`net.allow_via_proxy(host, proxy-url)`（字面量代理，args/env
改不了）与 `net.allow_via_env_proxy(host)`（源码显式委托环境
运营方，只读固定变量名）；逐跳 scope/scheme/userinfo 硬化与
TLS 按目标 hostname 校验不变，env 代理缺失/非法 fail-closed
绝不回退直连，NO_PROXY 不能绕行，curl 子进程 env 清除代理/
CA 覆盖变量，代理凭据永不进诊断，narrow 保留出口形态；
唯一跳过本地 DNS 私网检查（代理侧解析，信任边界见 SPEC）。
live 实测第 4 轮抓取任务改一行 cap 后在代理沙箱抓取成功、
数值与快照一致。小件：`time.format_offset/parse_offset`
（固定偏移、进位精确）、`str.char_len/char_slice`（码点视图，
字节语义保留）。回归 m13 net proxy fixture + m13 stdlib，
双后端（SCENARIOS.md 第 5 轮）。

### 第 4 轮（原未发布 1.1，并入 v1.2.0，2026-12-20）

dogfood 两个真实胶水工作流（程序与数据不进仓库，通解结论
见 SCENARIOS.md 第 4 轮）：离线解析/报告/日志汇总已可日常
替代（输出逐字一致、快 20–30×、行数 1.77–2.45×）；最大
发现是 net 在 fake-IP/代理出口沙箱整段不可用（第 5 轮修），
另记 time 只有 UTC、Unicode 字节语义两个小缺口。本轮只
记录不补能力。

### 第 3 轮（原未发布 1.1，并入 v1.2.0，2026-12-20）

先测后修（测试矩阵与证据见 SCENARIOS.md 第 3 轮）：权限面
越界必拒全过；探针抓到并修复 proc.run 每调用约 102 ms 的
poll 空等（SIGCHLD self-pipe，echo×10 1022→13.3 ms）、
proc 子进程 stdin 继承父进程（改 /dev/null）、net 重定向
到非 http(s) scheme 返回 Ok 与重定向循环不报错、json.parse
语法错误码与 SPEC 不一致（对齐 E_JSON_001）、re 每调用重
编译（16 项 pattern 缓存）、NaN 格式化 `-nan`。
加法新能力（新错误码 E_CSV_001/E_STR_002）：csv/html 模块、
map.bump/values/remove/keys_by_value、list.unique/sum/min/
max、json.stringify_pretty/items/get_*、str.pad_left/
pad_right/repeat/format、int/float 数学与 format_signed、
re.captures/find_captures（整匹配 leftmost-longest 不变）、
proc.run_with（stdin/env/cwd；env 拒绝 PATH 与 LD_/DYLD_
键）。诊断：未知模块列出模块表、for 非 List 点名 for。
行为变更明示：proc.run 子进程 stdin 不再继承（/dev/null）；
net.request 非 http(s) 重定向与超 5 跳改为报错；json.parse
语法错误码 E_JSON_002→E_JSON_001（与既有 SPEC 表对齐）。
场景矩阵 2.58× → 2.13×（533 vs 250 行）。

### 第 2 轮（原未发布 1.1，并入 v1.2.0，2026-12-20）

按 SCENARIOS.md 第 1 轮缺口清单补通用能力（均为加法，
1.0 兼容承诺内；新错误码 E_RE_001/E_TIME_001）：
io rename/remove/append、stat_size/stat_mtime；
net.request（method/body/请求头/重定向逐跳作用域复查）+
Response.headers + 通配 net 作用域；cap.narrow 只能收窄
声明作用域；result.error、option.is_some/is_none；
str/list/json/time/re 标准库补齐（正则为 Thompson NFA
无回溯子集）；for-in + break/continue。
场景矩阵 4.21× → 2.58×，无终态错误（SCENARIOS.md 第 2 轮）。

### 第 1 轮（原未发布 1.1，并入 v1.2.0，2026-12-20）

8 场景覆盖矩阵首测（SCENARIOS.md）：8/8 核心逻辑跑通、
输出与 Python 逐字一致，行数 1052 vs 250（4.21×）；
2 场景终态不对（无 rename/delete、无跨运行 append）与
S1/S2 缺口清单即第 2–5 轮补能力的依据。本轮只记录不补
能力。五轮后评估见 DESIGN.md「通用性打磨最终评估」。

## v1.0.0 — 2026-12-20（M10 收尾）

M9 复测后按 DESIGN.md「M9 复测结论与 1.0 评估」的四项清单
收尾，不加新语法：

- **运行时诊断 `expected` 定版**：`E_CAP_001` 的 `expected`
  填声明的 capability scope 原文（如 `"api.example.com"`）；
  `E_BUDGET` 填上限描述（`"cpu_ms <= 5000"`、`"mem_mb <= 64"`、
  `"net_bytes <= 1048576"`、`"io.write @limit <= 1 in fn f"`）。
  此前运行时诊断的 `expected` 为空字符串。编译期诊断不变。
- **发布形态定版**：`make dist` 产出
  `dist/moulang-1.0.0-linux-x86_64/`（预编译 `mouc` +
  `runtime/mou_rt.h` + `runtime/mou_rt.o` + 文档 +
  `SHA256SUMS`）与同名 `.tar.gz`。`runtime/` 必须与 `mouc`
  同级（mouc 按此定位运行时对象）。
- **平台定版**：v1.0 仅 Linux x86-64（C 后端与 asm 后端
  均是）。ARM64 C 后端未验证——运行时是可移植 C、生成 C
  无 x86 假设只是预期，未实测，不承诺可用；asm 后端只有
  x86-64 版。
- **`mem_mb` 语义定版**：按累计分配计、arena 不回收
  （SPEC_FOR_AI.md 预算节写明并给出长批处理的估算指导）。
- **兼容承诺**（SPEC_FOR_AI.md v1.0）：1.x 内错误码只增
  不改义、诊断字段只增不删；破坏性变更升 major 并在此明示。

已知未达（M9 数据，不阻塞日常胶水替代，排 1.1+）：
mouc 自编峰值 RSS 378MiB（目标 ≤256MiB）、mouc 体积
985KB（目标 ≤768KiB）、日志任务改需求 diff 2.75×
（目标 ≤1.5×）、日志任务 RSS 33.7MiB（Python 12.1MiB）。
根因与排期见 DESIGN.md M9 节「1.0 后排期」。

## 里程碑摘要（M0–M9）

- **M0**：lexer + parser + AST 打印。
- **M1**：语义检查（类型/效应/能力）+ 单行 JSON 诊断
  （稳定错误码、`expected`/`fix_hint`/`candidates`）。
- **M2**：C 后端 + 运行时，示例程序真跑通；能力作用域
  运行时逐次复查。
- **M3**：预算强制（cpu/mem/net_bytes）+ `@limit` 效应
  扣费 + 契约运行时检查 + proc/args 能力 + 递归深度
  保护。验收 `make test` 115/115。
- **M4**：x86-64 汇编后端（直出汇编、只调 as/ld），
  C 后端保留为对照；双后端 parity 测试。`make test` 136/136。
- **M5**：模块系统（`import` 平铺合并、限主文件目录树）+
  io 目录作用域 + 标准库补齐 + 抓取+报告场景验收。
- **M6**：自举达成——编译器本体用 Moulang 写（`selfhost/`，
  约 6800 行），A 编 B、全部用例诊断/AST/生成代码逐字节
  一致；C 版退役为 `bootstrap/` 存档。MIT 许可证、CI、
  `-Werror`、net 作用域加固。
- **M7**：三类场景任务（抓取报告/日志批处理/API 拼装）
  与 Python 同输入同输出对比 + 赛马实测（BENCH.md）；
  权限面/诊断/启动赢，文本批处理慢 Python 68 倍等输项
  如实记录并定 M8 改善清单与目标值。
- **M8**：逐项修 M7 输项——cpu 预算检查摊销（1024:1）、
  asm 后端标量拆箱、Map 改持久化 treap、块式 arena、
  标准库扩充（str.split/trim/contains/join/to_float、
  json 树 API、list.sort_by、io.list_dir 等）、运行时
  诊断补触发点位置/尝试值/fix_hint、DNS rebinding 防护
  （解析校验 + curl `--resolve` 固定）。
- **M9**：同任务同脚本全量复测（7 轮中位）：9 项目标
  6 项全达、3 项半达、无全未达；三类任务均快于 Python
  （日志 4341.5→47.2ms，快 Python 1.24 倍）；自举编译
  10.94→1.63s。结论：M10 收尾后进 v1.0.0。
