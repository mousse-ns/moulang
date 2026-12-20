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
```

双后端：C 后端与 x86-64 汇编后端行为一致（parity 测试覆盖）。
平台：v1.0 仅 Linux x86-64；ARM64 C 后端未验证，不承诺可用。

## 安装 / 分发

发布包（`make dist` 产出，或解开
`moulang-1.0.0-linux-x86_64.tar.gz`）：

```
moulang-1.0.0-linux-x86_64/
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

v1.0.0（M10 收尾，2026-12-20）：运行时诊断 `expected` 定版
（E_CAP_001 填声明 scope、E_BUDGET 填上限描述）、发布形态
定版（`make dist` + SHA256SUMS）、平台明写仅 Linux x86-64
（ARM64 未验证）、`mem_mb` 累计分配语义定版；兼容承诺见
SPEC_FOR_AI.md。M9 全量复测：三类场景任务（抓取报告、日志
批处理、API 数据拼装）同输入同输出对比 Python，Moulang
均更快；9 项目标 6 项全达、3 项半达。还输的如实记着：
自编峰值内存 378MiB、mouc 体积 985KB、日志任务 RSS 高于
Python。数据与方法见 [BENCH.md](BENCH.md)，版本记录见
[CHANGELOG.md](CHANGELOG.md)，设计决议见 [DESIGN.md](DESIGN.md)。
未发布 1.2（第 6–7 轮）：流式读写（Reader/Writer 句柄、
next_lines chunk、借用视图）、原子写（临时文件+rename）、
flock 文件锁；1M 行日志流式版内存 2130MiB→12–24MiB、
mem_mb 16 通过（逐行 re.captures 形态仍输，见 BENCH.md）。
net 会话重试/退避/限速（NetSession）+ 游标/页码分页
（Pager，预算与环路保护）、clock.now_ms/sleep_ms。

## 文档

- [CHANGELOG.md](CHANGELOG.md) — 版本与里程碑记录
- [DESIGN.md](DESIGN.md) — 设计与里程碑
- [SPEC_FOR_AI.md](SPEC_FOR_AI.md) — 给 agent 的语言手册
- [AGENTS.md](AGENTS.md) — 在本仓库干活的路由表
- [RESEARCH.md](RESEARCH.md) — 立项调研
