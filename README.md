# Moulang

一门给 AI agent 写、给人审的编译型语言。编译器用 C11 写，无第三方依赖。

定位：替代 agent 日常的 Python 胶水脚本（抓数据、写报告、调 API、批处理）。
核心设计：无环境权限（能力显式传入）、效应进函数签名、错误是值（Result）、
资源预算写进程序、诊断为 JSON 且带修复提示。

状态：M4 完成（C 后端 + x86-64 汇编后端双后端行为一致；汇编版只调 as/ld 不依赖 cc 构建，运行时为预编译 bootstrap 对象；预算/@limit 强制、契约运行时检查、args/proc 能力、递归深度保护；自举路线见 DESIGN.md）。
设计文档见 DESIGN.md，调研见 RESEARCH.md，agent 操作指南见 AGENTS.md。

构建与测试：`make test`（含 ASan/UBSan、build 运行与双后端 parity 测试；`make` 同时产出运行时对象 `runtime/mou_rt.o`）。
编译程序：`./mouc build examples/hello.mou -o build/hello`（C 后端，默认）或 `./mouc build --backend=asm examples/hello.mou -o build/hello`（汇编后端，只调 as/ld）
