# Working in this repository

| To write | Read |
|---|---|
| Moulang programs (`.mou`) | SPEC_FOR_AI.md (full rules + error codes), then examples/price_watch.mou |
| Compiler code (`compiler/main.c`) | RESEARCH.md compiler section; diagnostics must stay single-line JSON with stable codes; asm backend output must stay deterministic (no timestamps/paths/addresses) and cover every language feature the C backend does — parity is tested by tests/run_asm_parity.sh |
| Runtime (`runtime/mou_rt.c`) | SPEC_FOR_AI.md runtime + budget sections; capability scope must be re-checked at runtime; every effectful op charges @limit frames; generated code routes all returns through one epilogue (ensures/limit-pop/depth) — do not add a bypassing return path; `mou_asm_*` helpers are the asm backend's pointer ABI over MouVal (read inputs fully before writing *out — aliasing is allowed); MouVal/MouOption/MouResult must stay padding-free (int64 tag/has/ok) so boxed byte-compare equality is deterministic |
| Design changes | RESEARCH.md first; record the reason in DESIGN.md revision notes |

Build and test: `make test` (must be all green before reporting done).
