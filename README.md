# Moulang

一门给 AI agent 写、给人审的编译型语言。编译器用 C11 写，无第三方依赖。

定位：替代 agent 日常的 Python 胶水脚本（抓数据、写报告、调 API、批处理）。
核心设计：无环境权限（能力显式传入）、效应进函数签名、错误是值（Result）、
资源预算写进程序、诊断为 JSON 且带修复提示。

状态：M3 完成（生成 C 后端 + 运行时；预算/@limit 强制、契约运行时检查、args/proc 能力、递归深度保护；自举路线见 DESIGN.md，M4 汇编后端待做）。
设计文档见 DESIGN.md，调研见 RESEARCH.md，agent 操作指南见 AGENTS.md。

构建与测试：`make test`（含 ASan/UBSan 与 build 运行测试）。编译程序：`./mouc build examples/hello.mou -o build/hello`
