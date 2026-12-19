# Moulang

一门给 AI agent 写、给人审的编译型语言。编译器用 C11 写，无第三方依赖。

定位：替代 agent 日常的 Python 胶水脚本（抓数据、写报告、调 API、批处理）。
核心设计：无环境权限（能力显式传入）、效应进函数签名、错误是值（Result）、
资源预算写进程序、诊断为 JSON 且带修复提示。

状态：M1 完成（语义检查：类型/效应/能力/契约 + JSON 诊断 + SPEC_FOR_AI.md），M2 代码生成待做。
设计文档见 DESIGN.md，调研见 RESEARCH.md，agent 操作指南见 AGENTS.md。

构建与测试：`make test`
