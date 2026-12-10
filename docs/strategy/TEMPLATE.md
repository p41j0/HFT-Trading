# Strategy Spec Template

Gunakan template ini untuk **satu strategi saja**. Jangan menggabungkan beberapa
strategi dalam satu file. Ganti placeholder `<...>`; jangan menulis nama simbol
nyata di dokumen ini.

```markdown
# Strategy: <Nama Strategi>

Status: Draft | Review | Approved | Parked | Killed
Version: 0.1
Date: YYYY-MM-DD
Owner: <agent/operator>
Program: docs/strategy/PROGRAM.md
Gate: G0 (Spec) | G1 (Data) | G2 (Backtest) | G3 (Paper) | G4 (Demo) | G5 (Live)

## 1. Hypothesis and edge

- Hipotesis:
- Sumber edge:
- Mengapa edge bisa hilang:
- Bedanya dengan strategi existing:

## 2. Universe and data

- Symbol-agnostic: ya. Nama simbol tidak boleh di-hardcode.
- Symbol set: dari config/StrategySpec.
- Venue roles: fast/lead, slow/execution, hedge, reference.
- Data: top-of-book / depth / trades / multi-instrumen.
- Latency/clock: sumber timestamp, sinkronisasi, batas umur quote.
- Data quality: stale, gap, out-of-order, duplikat.

## 3. Regime and session

- Regime yang diizinkan:
- Session/window:
- News/event blackout:
- Volatility filter:
- Alasan:

## 4. Entry

- Trigger:
- Konfirmasi:
- Filter biaya: spread, komisi, slippage buffer.
- Filter kualitas: quote age, spread cap, depth, flow.
- Cooldown dan max entry:
- Signal fields: venue, side, qty, reference_price, edge_points, confidence,
  signal_px, horizon.

## 5. Exit

- TP:
- SL:
- Time stop / max holding:
- Exit karena edge hilang/regime berubah:
- Trailing/breakeven:
- Spread gate: TP/gap boleh ditahan; SL tidak boleh ditahan.
- Urutan prioritas exit:
- Larangan: averaging down, martingale, menutup satu kaki hedge di luar policy.

## 6. Sizing and risk

- Size mode: fixed | risk-based | volatility-scaled.
- Per-trade risk:
- Max notional/position:
- Max open positions:
- Daily loss / drawdown:
- Per-strategy budget:
- Portfolio cap dan korelasi:
- Kill switch:

## 7. Execution and anti-toxicity

- Order type: market | limit | stop | post-only.
- TTL / cancel policy:
- Max slippage/deviation:
- Child slicing (TWAP/VWAP) jika perlu:
- Min resting time:
- Batas cancel/replace dan order-to-trade:
- Markout yang dipantau:
- Per-venue scorecard:
- Larangan: quote stuffing, spoofing, melanggar aturan broker.

## 8. Parameters and adaptive bounds

| Parameter | Unit | Default | Min | Max | Mode | Cadence | Evidence |
|---|---|---|---|---|---|---|---|
| `<param>` | points/ms/% | `<value>` | `<min>` | `<max>` | fixed/bounded/regime | `<...>` | `<...>` |

Aturan:

- Mode awal `fixed`.
- `bounded`/`regime` hanya setelah bukti.
- Freeze switch mengembalikan baseline.
- Nilai per simbol ada di config, bukan di kode/dokumen.
- Semua perubahan dicatat di audit/telemetry.

## 9. Failure modes and kill criteria

- False signal / edge decay:
- Latency asymmetry:
- Stale/out-of-order quote:
- Clock skew:
- Broker reject / fill mode:
- Toxic markout:
- Venue outage:
- Config/symbol mapping error:
- Kill criteria (angka/ambang):
- Tindakan setelah kill: flatten? stop? rollback?

## 10. Metrics and acceptance

- Alpha: net edge after cost, hit rate, PnL, drawdown, capacity.
- Execution: markout 100 ms/1 s/10 s, fill rate, slippage,
  cancel/replace, order-to-trade, rejects.
- Risk: exposure, daily loss, max holding, correlation.
- Data: stale, gaps, clock skew, latency.
- Stability: restart/recovery, orphan/duplicate.
- Ambang acceptance (disetujui operator di G0):
  - `<metrik>` >= / <= `<nilai>`
- Baseline pembanding:

## 11. Backtest and replay

- Dataset dan periode:
- Biaya: spread, komisi, slippage, latency.
- Out-of-sample / walk-forward:
- Regime split:
- Sensitivity parameter:
- Look-ahead check:
- Replay parity:
- Batasan backtester:

## 12. Demo and live gates

- G0 Spec:
- G1 Data/replay:
- G2 Backtest:
- G3 Paper/simulation:
- G4 Demo (N hari, bukti):
- G5 Limited live/scale:
- Rollback plan:

## 13. Config mapping

- Strategy id/version:
- Config keys:
- Symbol set dan per-symbol overrides:
- Venue ids/roles:
- Feature flag:
- Default aman jika config tidak lengkap:
- Validasi `--check-config`:

## 14. Open questions

- ...
- ...

## 15. Decision log

| Tanggal | Keputusan | Alasan |
|---|---|---|
| YYYY-MM-DD | Draft dibuat | ... |
```

## Checklist sebelum G0

- [ ] Hipotesis dan sumber edge jelas.
- [ ] Tidak ada nama simbol nyata di dokumen/kode.
- [ ] Data requirement realistis dan tersedia.
- [ ] Entry/exit/sizing/risk/execution lengkap.
- [ ] Parameter schema punya unit, default, min/max, mode.
- [ ] Failure modes dan kill criteria terukur.
- [ ] Metrik dan ambang acceptance disetujui operator.
- [ ] Backtest/replay/demo plan jelas.
- [ ] Tidak ada bypass risk/execution guard.

## Checklist sebelum G2

- [ ] Biaya realistis dimasukkan.
- [ ] Tidak ada look-ahead.
- [ ] Out-of-sample dan regime split.
- [ ] Sensitivitas parameter diuji.
- [ ] Hasil tidak bergantung pada satu simbol/periode.
- [ ] Kill criteria diuji di simulation.
