# Program Strategy Trading

Status: Draft v0.1 — 2026-12-10
Owner: agent (draft) / operator (approval)
Scope: program 12 kandidat strategi, satu dokumen per strategi, satu strategi aktif.

## 1. Tujuan

Mengubah `hft-platform` dari **execution & gap-capture engine** menjadi
**strategy trading platform** secara bertahap: setiap strategi punya hipotesis,
spec, policy, telemetry, dan gate promosi yang jelas.

Program ini **bukan** komitmen untuk menambah 12 strategi sekaligus. 12 adalah
backlog kandidat; implementasi dilakukan satu per satu dan boleh berhenti kapan
saja jika bukti tidak cukup.

## 2. Non-goals

- Tidak menambah 12 strategi dalam satu batch.
- Tidak menaruh nama simbol di kode atau dokumen strategi.
- Tidak membuat parameter adaptif tanpa batas, bukti, dan tombol freeze.
- Tidak melewati gate demo untuk mengejar live.
- Tidak menjanjikan profit atau edge yang belum terukur.
- Tidak memakai taktik yang memicu toxic-flow/broker penalty.
- Tidak menulis ulang execution, risk, recovery, atau EA bridge yang sudah ada.

## 3. Prinsip kerja

1. **Symbol-agnostic**: kode strategi hanya mengenal `symbol` dari config.
   Nama simbol tidak boleh di-hardcode di dokumen, kode, atau test baru.
2. **One strategy, one document**: dokumen ini hanya indeks dan aturan program.
   Setiap strategi punya file spec sendiri.
3. **WIP = 1**: hanya satu strategi boleh berada di tahap implementasi/demo.
   Dokumen kandidat berikutnya boleh disiapkan, tetapi belum boleh masuk kode.
4. **Gate-based**: tidak ada lompat dari ide ke live.
5. **Evidence-first**: baseline → hipotesis → perubahan kecil → ukur → putuskan.
6. **Adaptive but bounded**: parameter adaptif harus punya unit, min/max,
   cadence, bukti, dan freeze switch.
7. **Safety first**: risk limit, kill switch, dan execution guard tidak boleh
   dilewati oleh strategi mana pun.

## 4. Arsitektur target

- `StrategySpec` — hipotesis, universe, sesi, entry, exit, sizing, risk budget,
  execution profile, parameter schema, kill criteria.
- `IStrategy` — menghasilkan sinyal + edge + confidence + horizon.
- `TradePolicy` — entry gate, exit policy, max holding, cooldown, kill criteria.
- `ExecutionPolicy` — order type, TTL, post-only/limit, markout/toxicity limits.
- `PortfolioAllocator` — alokasi antar strategi/simbol, exposure, drawdown,
  on/off, korelasi.
- `StrategyRegistry` — versi, status promosi, feature flag.
- Telemetry — signal→order→fill→markout→PnL per strategi/venue/regime.
- Promotion pipeline — backtest → replay → paper → demo → limited live → scale.

Implementasi memakai primitif yang sudah ada (`IStrategy`, risk, execution,
recovery, backtest) dan tidak menduplikasi logika yang sudah teruji.

## 5. Backlog 12 kandidat

Urutan adalah prioritas, bukan jadwal. Semua nama strategi tanpa suffix simbol.
Status awal: `candidate`, `spec`, `backtest`, `paper`, `demo`, `live`, `parked`,
`killed`.

### Wave 1 — top-of-book, reuse tinggi, risiko eksekusi rendah

| # | Strategi | Hipotesis singkat | Data | Kompleksitas | Status |
|---|---|---|---|---|---|
| 1 | Lead-Lag Persistence | Lead venue layak diikuti hanya jika persistensi N print terpenuhi. | Top-of-book | Rendah | spec |
| 2 | Gap Exhaustion Fade | Gap yang stretched dan melambat lebih baik di-fade daripada di-follow. | Top-of-book | Rendah–sedang | candidate |
| 3 | Session Transition Momentum | Momentum meningkat di sekitar transisi sesi. | Top-of-book + jam sesi | Rendah | candidate |
| 4 | Volatility-Regime Mean Reversion | Mean reversion hanya bekerja di regime volatilitas rendah. | Top-of-book + vol | Sedang | candidate |
| 5 | Gap Failure Reversal | Gap yang gagal konvergen dan fast price berbalik memberi sinyal reversal. | Top-of-book | Rendah–sedang | candidate |

### Wave 2 — butuh depth/trades, data-dependent

| # | Strategi | Hipotesis singkat | Data | Kompleksitas | Status |
|---|---|---|---|---|---|
| 6 | Liquidity Vacuum Breakout | Breakout valid saat depth menipis dan spread melebar. | L2/depth | Tinggi | candidate |
| 7 | Order-Flow Absorption | Aggressive flow yang diserap di suatu level memberi fade opportunity. | Trades + depth | Tinggi | candidate |
| 8 | Imbalance Exhaustion Reversal | Imbalance ekstrem yang berhenti berkembang adalah titik reversal. | L2 | Sedang–tinggi | candidate |
| 9 | Microprice Divergence Reversion | Microprice vs mid yang menyimpang kembali ke referensi. | L2 | Sedang | candidate |

### Wave 3 — multi-symbol/ML, kompleksitas tertinggi

| # | Strategi | Hipotesis singkat | Data | Kompleksitas | Status |
|---|---|---|---|---|---|
| 10 | Cross-Asset Lead-Lag | Satu instrumen memimpin instrumen lain dengan lag terukur. | Multi-instrumen | Tinggi | candidate |
| 11 | Residual Statistical Arbitrage | Residual basket kembali ke mean setelah shock. | Multi-instrumen | Tinggi | candidate |
| 12 | Meta-Labeled Signal Filter | ML meta-labeling memfilter/men-sizing sinyal existing. | Fitur + label sinyal | Sedang–tinggi | candidate |

Catatan: beberapa kandidat memakai primitif yang sudah ada. Itu berarti
statusnya **productization**, bukan class baru. Setiap kandidat tetap punya
spec sendiri sebelum masuk kode.

## 6. Urutan eksekusi yang disarankan

1. **Lead-Lag Persistence** — validasi proses dengan risiko terendah karena
   primitifnya sudah ada. Fokus: spec, policy, telemetry, gate.
2. **Gap Exhaustion Fade** — alpha baru pertama; menguji apakah policy layer
   menambah nilai dibanding mekanisme gap yang ada.
3. **Session Transition Momentum** — genre berbeda (waktu), untuk menguji
   kerangka di luar gap.

Setelah 3 strategi, lakukan **stop/go review**:

- Tidak ada edge setelah biaya dan markout → stop, revisi hipotesis.
- Ada edge dan proses stabil → lanjut Wave 2.
- 12 tetap backlog; tidak wajib dipakai semua.

## 7. Gate promosi

| Gate | Nama | Bukti minimum | Gagal → |
|---|---|---|---|
| G0 | Spec approved | Dokumen strategi lengkap, parameter schema, risk budget, metrik, kill criteria | park |
| G1 | Data/replay parity | Data cukup, tidak ada look-ahead, replay cocok dengan sample | park |
| G2 | Backtest after cost | Edge positif setelah spread/komisi/slippage; robust lintas regime | park |
| G3 | Simulation/paper | Tidak ada orphan/duplicate; risk limit dipatuhi | park |
| G4 | Demo | Fill nyata, markout/toxicity dalam batas, N hari, tanpa insiden kritis | park |
| G5 | Limited live/scale | Size kecil, kill switch, monitoring, rollback terbukti | rollback |

Tidak ada gate yang boleh dilewati. `N` dan ambang numerik ditetapkan operator
pada G0, bukan diasumsikan oleh agent.

## 8. Metrik wajib

- **Alpha**: edge setelah biaya, hit rate, PnL, drawdown, capacity.
- **Execution**: markout 100 ms/1 s/10 s, fill rate, slippage,
  cancel/replace ratio, order-to-trade ratio, reject rate.
- **Risk**: exposure, daily loss, max holding, korelasi.
- **Data**: stale ticks, gaps, clock skew, latency.
- **Stability**: restart/recovery, tidak ada order ganda/orphan.

Setiap metrik harus punya definisi, unit, sumber data, dan ambang yang disetujui
di G0.

## 9. Aturan adaptive configuration

- Setiap parameter punya: nama, unit, default, min, max, mode
  (`fixed|bounded|regime`), cadence, dan sumber bukti.
- Mode awal setiap strategi baru adalah `fixed`. `bounded`/`regime` hanya boleh
  setelah ada bukti dari backtest/replay/demo.
- Adaptasi tidak boleh mengubah risk limit global atau melewati kill switch.
- Semua perubahan parameter adaptif dicatat di telemetry/audit.
- Ada freeze switch per strategi; freeze mengembalikan parameter ke baseline.
- Nilai per simbol berada di config, bukan di kode atau dokumen spec.

## 10. Risiko program

- **Overfitting**: 12 kandidat memperbesar risiko. Mitigasi: WIP=1, out-of-sample,
  biaya realistis, stop/go setelah 3 strategi.
- **Data tidak memadai**: Wave 2/3 bergantung pada depth/trades/multi-instrumen.
  Mitigasi: G1 data gate sebelum implementasi.
- **Toxic flow**: strategi latency bisa memicu broker penalty. Mitigasi:
  execution policy, markout, cancel ratio, per-venue scorecard.
- **Kompleksitas operasional**: banyak strategi = banyak state. Mitigasi:
  registry, feature flag, kill switch, dokumentasi per strategi.
- **Kapital terfragmentasi**: alokasi portfolio ditunda sampai 2–3 strategi lulus
  G4.

## 11. Peran

- **Agent**: menulis spec, implementasi kecil, test, telemetry, analisis,
  dokumentasi, commit logis.
- **Operator**: menetapkan risk budget/ambang, menjalankan demo, menilai
  kepatuhan broker, memberi keputusan promote/park/kill.
- **Keputusan go-live**: milik operator; agent hanya menyediakan bukti dan alat.

## 12. Ritme dan estimasi

- Setup program + template: sekitar 1–2 sesi.
- Per strategi: sekitar 3–6 sesi engineering + periode demo (tergantung operator).
- 12 strategi adalah program multi-bulan, bukan sprint.
- Implementasi tidak diparalelkan. Satu strategi aktif; satu dokumen kandidat
  berikutnya boleh disiapkan.

## 13. Registry dokumen

| Dokumen | Isi |
|---|---|
| `docs/strategy/PROGRAM.md` | Dokumen ini: aturan, backlog, gate, WIP. |
| `docs/strategy/TEMPLATE.md` | Template satu dokumen per strategi. |
| `docs/strategy/01-lead-lag-persistence.md` | Spec Draft Lead-Lag Persistence. |

Dokumen strategi berikutnya: `docs/strategy/NN-<nama>.md`, satu file per
strategi. Jangan menggabungkan beberapa spec dalam satu file.

## 14. Keputusan terbuka

- Ketersediaan data: top-of-book, depth, trades, multi-instrumen.
- Risk budget dan ambang acceptance.
- Batas broker untuk cancel/replace, order-to-trade, dan markout.
- Strategi pertama: Lead-Lag Persistence (proses) atau Gap Exhaustion Fade
  (alpha baru pertama).
- Apakah Lead-Lag Persistence memakai primitif `leadlag` yang ada atau unit
  baru di belakang feature flag.

## 15. Decision log

| Tanggal | Keputusan | Alasan |
|---|---|---|
| 2026-12-10 | Program 12 kandidat dibuat; WIP=1; Lead-Lag Persistence masuk G0 Draft | Mulai dari primitif yang sudah ada untuk validasi proses |
| 2026-12-10 | Lead-Lag Persistence G0 approved; thin slice config-only di belakang feature flag | Operator menyetujui rekomendasi audit; G1 data/replay berikutnya |
| 2026-12-10 | Thin slice Lead-Lag selesai di level kode: warning exit, RTTI gate, preset backend | UI editor dan G1 dataset/replay belum; WIP tetap Lead-Lag |
| 2026-12-10 | UI editor Lead-Lag ditambahkan ke Strategy Trading | Tipe tetap config-only; editor parameter dan status feature flag tersedia |

## 16. Referensi

- `AGENTS.md` — aturan repo, build/test, contract freeze.
- `docs/architecture.md` — component map dan strategy wiring.
- `docs/runbook.md` — operasi, config, failure modes.
- `docs/install-vps-c-hft.md` — deployment VPS.
