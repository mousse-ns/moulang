# Moulang

一门给 AI agent 写、给人审的编译型语言。编译器已自举：本体用 Moulang 写（selfhost/），C11 版退役为 bootstrap/ 存档，无第三方依赖。

定位：替代 agent 日常的 Python 胶水脚本（抓数据、写报告、调 API、批处理）。
核心设计：无环境权限（能力显式传入）、效应进函数签名、错误是值（Result）、
资源预算写进程序、诊断为 JSON 且带修复提示。

状态：M9 全量复测完成（2026-12-20：同一套三任务与赛马脚本原样重跑 7 轮中位，与 M7 逐项对比见 BENCH.md M9 节——日志任务 4341.5→47.2ms 已快于 Python 58.4ms、kernel asm 2354.5→30.9ms、API 10× 规模完成、自举编译 1.63s 快于 cc 编等价 C 版；M7 目标 9 项 6 项全达、3 项半达，未达成：mouc 自编 RSS 378.5MiB>256MiB、mouc 985,288B>768KiB、日志改需求 diff 2.75×>1.5×、运行时诊断 expected 为空、日志 RSS 33.7MiB 高于 Python 12.1MiB，原因与 1.0 建议见 DESIGN.md M9 节：先做 M10 收尾再打 v1.0.0）。M8 性能与标准库改善完成（2026-12-20：预算检查摊销、asm 拆箱、Map 持久化 treap、块式 arena、split/trim/contains/join/to_float/sort_by/JSON 树/io.list_dir/显式数值转换、C 后端链预编译 runtime.o、运行时诊断带位置/尝试值/fix_hint、gc-sections 瘦身、DNS rebinding 防护，详见 DESIGN.md M8 节）。M6 自举完成（2026-12-20，编译器本体 selfhost/ 约 6800 行 Moulang，A/B 对全部用例诊断/AST/双后端生成代码逐字节一致，`make selfhost` 验收；M5：模块系统 import 平铺合并、io 目录作用域、str/list/map/err/option 标准库补齐、容器深相等；C 后端 + x86-64 汇编后端双后端行为一致，汇编版只调 as/ld 不依赖 cc 构建，运行时为预编译 bootstrap 对象；预算/@limit 强制、契约运行时检查、args/proc 能力、递归深度保护；真实任务验收 apps/ssd_watch.mou 抓 TrendForce SSD/NAND 行情出报告，双后端一致；自举路线见 DESIGN.md）。
M7 实战对比、M8 改善与 M9 全量复测见 BENCH.md（三任务 Moulang vs Python 同输入同输出对比、编译/运行/内存/体积赛马、诊断注入、改需求 diff；结论不美化，未达成项在 BENCH.md M9 节与 DESIGN.md M9 节）。
设计文档见 DESIGN.md，调研见 RESEARCH.md，agent 操作指南见 AGENTS.md。许可证：MIT（见 LICENSE）。

构建与测试：`make`（bootstrap 编译 selfhost 产出默认 `mouc`，asm 后端；同时产出运行时对象 `runtime/mou_rt.o`）；`make test`（含 ASan/UBSan、build 运行、双后端 parity 与 selfhost 对等比对子集）；`make selfhost`（完整自举验收：A 编 B、全部用例逐字节比对）。
编译程序：`./mouc build examples/hello.mou -o build/hello`（C 后端，默认）或 `./mouc build --backend=asm examples/hello.mou -o build/hello`（汇编后端，只调 as/ld）
SSD 行情：`./mouc build apps/ssd_watch.mou -o build/ssd_watch && ./build/ssd_watch`（live 抓 TrendForce 写 build/ssd_report.md；加 `offline` 参数解析 apps/ssd_snapshot.html 快照）
实测复现：`sh bench/run_bench.sh`（离线，约 5 分钟，7 轮取中位；`--quick` 3 轮跳过自举编译赛马），原始数据写 bench/results/results.json，结论见 BENCH.md。
