# docs/ — index

Navigation map for the documentation. Start here.

## Getting started

| Doc | What it covers |
|---|---|
| `../README.md` | Project overview, build, quick start. |
| `usage.md` | CLI usage, config keys, all run modes. |
| `runbook.md` | Operational runbook: start/stop, ports, common failures. |
| `architecture.md` | Component map, threads, shared-memory + EA wire contracts. |
| `colocation.md` | Deployment/colocation notes. |
| `ui.md` | Desktop UI (ImGui bridge) layout and controls. |

## Strategy program

| Doc | What it covers |
|---|---|
| `strategy/PROGRAM.md` | Program 12 kandidat, prioritas, WIP, gate promosi. |
| `strategy/TEMPLATE.md` | Template satu dokumen per strategi. |
| `strategy/01-lead-lag-persistence.md` | Spec Draft Lead-Lag Persistence. |

## Configuration

| Doc | What it covers |
|---|---|
| `../config/README.md` | **Index of every config file** (mode/venue/symbols/purpose). Read this before picking a config. |

## Reviews & findings

| Doc | What it covers |
|---|---|
| `code-review-2026-11-24.md` | Earlier code review (accepted format template). |
| `saran-perbaikan-risiko.md` | Risk-handling improvement notes. |

## Engineering pipeline reports

Archived by month under `pipeline/`. The **final** report is the entry point.

| Doc | What it covers |
|---|---|
| `pipeline/2026-12/pipeline-final-report-2026-12-04.md` | **Start here** — consolidated F0–F8 + live verification + residual risks + pre-merge checklist. |
| `pipeline/2026-12/baseline-f0-2026-12-04.md` | F0 baseline + Contract Freeze List. |
| `pipeline/2026-12/f1-gates-2026-12-04.md` | F1 test/debug gate matrix. |
| `pipeline/2026-12/code-review-f2-2026-12-04.md` | F2 discovery review (findings). |
| `pipeline/2026-12/f5-regression-2026-12-04.md` | F5 full regression. |
| `pipeline/2026-12/code-review-f6-2026-12-04.md` | F6 verification review (diff-scoped). |
| `pipeline/2026-12/f7-live-gate-2026-12-04.md` | F7 live/manual gate. |
| `pipeline/2026-12/f7-live-scenarios-2026-12-04.md` | Four-scenario live ORDER cycles. |
| `pipeline/2026-12/f8-closeout-2026-12-04.md` | F8 closeout. |
| `pipeline/2026-12/ci-gates-2026-12-04.md` | Fuzz + ONNX gate fixes. |

## Conventions

- Source of truth for gates: `.github/workflows/ci.yml`; for agent rules:
  `../AGENTS.md`. If a doc disagrees with those, trust the code/CI.
- Pipeline reports are dated `YYYY-MM-DD` and grouped by `pipeline/YYYY-MM/`.
