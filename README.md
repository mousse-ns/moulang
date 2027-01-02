# Moulang

一门给 AI agent 写、给人审的编译型语言。定位是替代 agent 日常的
Python 胶水脚本：抓数据、写报告、调 API、批处理。

编译器已自举：本体用 Moulang 写（`selfhost/`，约 6800 行），
C11 版退役为 `bootstrap/` 存档。无第三方依赖，MIT 许可证。

## 为什么

agent 写的脚本通常跑在 ambient authority 下：能读什么、能连哪、
能花多少资源，全靠自觉。Moulang 把这些写进程序本身：

- **无环境权限**：文件、网络、时钟等能力显式传入，作用域逐次复查
- **效应进签名**：函数能干什么，看签名就知道
- **错误是值**：`Result` + 稳定错误码，没有异常
- **资源预算写进程序**：cpu / 内存 / 网络字节数，超了就停
- **诊断为 JSON 且带修复提示**：给 agent 改错用的，不是给人看的散文
- **一种操作一种写法**，无隐式转换

## 长什么样

```moulang
program hello {
  budget { cpu_ms: 5000, mem_mb: 64, net_bytes: 0 }
  caps {
    out: io.write("hello.txt"),
    inp: io.read("hello.txt"),
    stdout: io.write("/dev/stdout")
  }
}

fn main(caps: Caps) -> Result<Unit, Err> effects [io.write, io.read]
  requires true
{
  caps.out.write("hello moulang\n")?
  let msg = caps.inp.read()?
  caps.stdout.write(msg)?
  return ok(unit)
}
```

真实任务形态见 `examples/price_watch.mou`：限定域名抓价格、出报告。

## 跑起来

```sh
make            # bootstrap 编译 selfhost，产出 ./mouc
make test       # 全量测试（含 ASan/UBSan、双后端 parity、自举对等子集）
make selfhost   # 完整自举验收：A 编 B，全部用例逐字节比对
./mouc build examples/hello.mou -o build/hello
./mouc build --backend=asm examples/hello.mou -o build/hello  # 只调 as/ld
./mouc fmt --check selfhost/*.mou   # 格式化检查（-w 原地写回，- 读 stdin）
./mouc lsp                          # 语言服务器（stdio，LSP：诊断/格式化/符号/hover/定义/补全/引用/重命名）
./mouc vendor [--check]             # 依赖 vendoring + 哈希锁（mou.json -> vendor/）
```

双后端：C 后端与 x86-64 汇编后端行为一致（parity 测试覆盖）。
平台：仅 Linux x86-64（v1.15.0）；ARM64 C 后端未验证，不承诺可用。

## 安装 / 分发

发布包（`make dist` 产出，或解开
`moulang-1.15.0-linux-x86_64.tar.gz`）：

```
moulang-1.15.0-linux-x86_64/
  mouc                 # 预编译编译器（Linux x86-64）
  runtime/mou_rt.h     # 运行时头文件（C 后端生成代码 include 它）
  runtime/mou_rt.o     # 预编译运行时对象（两后端都链它）
  README.md  SPEC_FOR_AI.md  CHANGELOG.md  BENCH.md  LICENSE
  SHA256SUMS           # 上述文件的 SHA-256 校验和
```

`runtime/` 必须与 `mouc` 保持同级——mouc 在自身所在目录的
`runtime/` 下找运行时对象（找不到时退到当前目录的 `runtime/`），
缺失报 `E_BUILD_001`。校验完整性：`sha256sum -c SHA256SUMS`。
使用发布包不需要 cc 构建编译器本身；C 后端编程序时调用系统
cc，asm 后端只调用系统 `as`/`ld`。从源码构建见上节 `make`。

## 状态

v1.15.0（2027-01-02）：摩擦清仓——清掉记了多日的四处摩擦：
`result.or(r, fallback)` 容错默认值（与 option.or 对称）、
`str.rfind` 末次出现（字节偏移）、`Reader.read_some(max)`
不精确填充的流式读（至多一次 read()，管道有多少读多少；
read_chunk 的精确填充语义不变并写明）、未知模块成员诊断
只列该模块成员（不再整段倒标准库目录）。验收 m21 套件
7 PASS、LSP 套件 122 PASS、make test 全绿（768 PASS）、
make selfhost A==B 301/0。
v1.14.0（2027-01-01）：LSP 跨文件 references + rename——
initialize 给工作区根（rootUri/workspaceFolders/rootPath）
时顶层 fn/struct/program 的 references 列全部 importer
使用处、rename 一次改声明与全部文件（未保存打开文档
优先，遮蔽/同名自声明不误报，扫描有界跳过 vendor/隐藏/
符号链接）；无根退回当前文档，局部始终只当前文档。
验收 LSP 套件 121 PASS、make test 全绿（749 PASS）、
make selfhost A==B 292/0。
v1.13.0（2026-12-31）：git 依赖——mou.json 可声明
{"git": url, "rev": 完整 commit}（可选 subdir），vendor
克隆到临时目录、detached checkout 核对 HEAD、按路径依赖
同规则拷贝、删克隆，锁记 git+url#rev。URL 只许 https/file
且拒 userinfo，分支/标签拒绝，git 中和配置运行（无用户
config/hooks、只许 https/file 传输）。验收 vendor 套件
41 PASS、make test 全绿（727 PASS）、make selfhost
A==B 292/0。
v1.12.0（2026-12-30）：LSP rename——prepareRename 返回
{range, placeholder}，rename 返回 WorkspaceEdit 覆盖当前
文档全部出现处（与 references 共用出现处扫描，遮蔽不串，
caps 参数可改）；import 符号/字段/字符串内回 null，非法/
关键字 newName 回 -32602。验收 LSP 套件 99 PASS、make
test 全绿（705 PASS）、make selfhost A==B 292/0。
v1.11.0（2026-12-29）：LSP completion + references——
补全候选来自作用域内局部（遮蔽正确）、同文件与 import
顶层声明、模块名/内置/关键字，前缀过滤同名去重；
「模块名.」后补成员（成员表与 sema 分发一致），文档
语法无效时退化 token 扫描仍可补；references 同解析
复核当前文档使用处，遮蔽不串。验收 LSP 套件 78 PASS、
make test 全绿（684 PASS）、make selfhost A==B 292/0。
v1.10.0（2026-12-28）：LSP hover + go-to-definition——
光标标识符按 AST 位置分类与作用域行走解析（遮蔽、let
初始化器/for iterable 看外层），顶层声明同文件与 import
（含传递）跨文件跳转，hover 给含契约头的声明原文；字段/
方法/字符串/注释内不误报，未知回 null。验收 LSP 套件
53 PASS、make test 全绿（659 PASS）、make selfhost
A==B 292/0。
v1.9.0（2026-12-27）：moufmt 结构重排——多语句挤在一行的
语句块强制展开、一语句一行（单语句一行块惯例保留，struct/
record update/caps/budget 不展开，只展开挤压永不合并作者
断行）；token 等价/幂等/AST 等价不变，LSP formatting 同步
获得。验收 fmt 套件 145 PASS、dogfood 全仓改动 4 文件
+207/-119、make test 全绿、make selfhost A==B 292/0。
v1.8.0（2026-12-26）：分代回收——minor 只标记 young 代，
old 代假定存活，major 全量回收周期性触发；老容器改写指向
young 的路径全审计（remembered set 写屏障 + 注册表显式扫描
+ root-held 不晋升）。自编译 GC 开约 2.35s（v1.7 约 2.7–3.0s）、
峰值 RSS 约 250MiB（v1.7 约 318MiB）；mem_mb 口径与宿主逃生口
不变。验收 m20 分代回收双后端（plain + 钉阈值）、make test
全绿、make selfhost A==B。
v1.7.0（2026-12-25）：包管理第一步——`mouc vendor [--check]`
路径依赖 vendoring + mou.lock.json 内容哈希锁（无注册中心、
无网络抓取）；vendor 树进仓库后 import "vendor/<name>/..."。
验收 tests/run_vendor.sh 19 PASS、make test 全绿、
make selfhost A==B 289/0。
v1.6.0（2026-12-24）：极简 LSP——`mouc lsp` stdio JSON-RPC，
全量同步诊断/格式化/文档符号，诊断改可捕获值线程化。
v1.5.0（2026-12-23）：moufmt——`mouc fmt [--check] [-w]`
token 流重排，注释/f-string 逐字保留、只改空白；全仓
115 文件幂等+token+AST 等价验证并 dogfood 格式化 27 文件。
验收 make test 544 PASS、make selfhost 613 PASS。
v1.4.0（2026-12-22）：保守式 mark-sweep GC 进运行时，治
arena 不回收——逐行 re.captures 长批处理不再按累计分配涨
内存（30 万次 churn RSS 197→41–55MiB、mem_mb 32 通过），
自编译 RSS 283→221MiB（破 256MiB 目标，时间 +76% 如实记）。
mem_mb 口径不变（arena 驻留），驻留现在会随回收下降，
预算按峰值活集估。数据见 BENCH.md v1.4 节。
v1.3.0（2026-12-21）：字符串插值 `f"...{expr}..."`
（标量限定，lexer 脱糖）+ record update `{ ..s, field: v }`
（基值求值一次），治行数比与结构体线程化 diff：场景
621→614 行（2.05×），bench logstats 改需求 diff
2.75×→2.0×。验收 make test 419 PASS、make selfhost
607 PASS A/B 逐字节一致。
v1.2.1（2026-12-21）：合并 PR #1 Tier 1 性能优化
（runtime 正则/分配/IO + selfhost 编译器），1M 行逐行
re.captures 时间与 Python 同量级（内存仍输），自编译
272MiB。v1.2.0（2026-12-20）：v1.0.0 后八轮通用性打磨定版
（原未发布 1.1 的第 1–5 轮一并并入）。标准库大补
（re/csv/html/json/time/str/list、hash/enc/glob）、
io rename/remove/append + 目录递归 walk、net.request
+ 显式代理出口 + 会话重试/退避/限速 + 游标/页码分页、
流式读写（Reader/Writer、next_lines chunk、借用视图）、
原子写 + flock 文件锁、cap.narrow、for-in、
proc.run_with。场景矩阵复测：原 8 场景对 Python 同输入
同输出 8/8 逐字一致，行数 533 vs 250（2.13×）；含流式
场景 9/9，621 vs 300（2.07×）。1M 行日志流式版内存
2130MiB→12–24MiB、mem_mb 16 通过。还输的如实记着：
逐行 re.captures 形态内存 308–389MiB（Python
13MiB，时间同量级）、无生态库、无 REPL、proc 无并行/长驻。
验收：make test 382 PASS、make selfhost 551 PASS
A/B 逐字节一致、CI 绿。平台仅 Linux x86-64（ARM64
未验证）；兼容承诺见 SPEC_FOR_AI.md。数据与方法见
[BENCH.md](BENCH.md)，版本记录见 [CHANGELOG.md](CHANGELOG.md)，
设计决议与诚实评估见 [DESIGN.md](DESIGN.md)。

## 文档

- [CHANGELOG.md](CHANGELOG.md) — 版本与里程碑记录
- [DESIGN.md](DESIGN.md) — 设计与里程碑
- [SPEC_FOR_AI.md](SPEC_FOR_AI.md) — 给 agent 的语言手册
- [AGENTS.md](AGENTS.md) — 在本仓库干活的路由表
- [RESEARCH.md](RESEARCH.md) — 立项调研
