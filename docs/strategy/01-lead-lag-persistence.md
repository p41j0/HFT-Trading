# Strategy: Lead-Lag Persistence

Status: Draft (G0 pending)
Version: 0.1
Date: 2026-12-10
Owner: agent (draft) / operator (approval)
Program: `docs/strategy/PROGRAM.md`
Template: `docs/strategy/TEMPLATE.md`

## 1. Hypothesis and edge

- **Hipotesis**: venue cepat (lead) kadang sudah memasukkan informasi lebih dulu
  daripada venue lambat (slow). Entry di venue lambat layak dilakukan hanya jika
  lead tersebut **persisten** selama beberapa print, bukan satu tick noise.
- **Sumber edge**: perbedaan kecepatan update quote antar-venue dan keterlambatan
  penyesuaian quote di venue eksekusi.
- **Mengapa edge bisa hilang**: latency venue berubah, spread melebar, venue
  lambat mengejar lebih cepat, biaya eksekusi naik, atau broker membatasi
  cancel/replace.
- **Beda dengan strategi existing**: `Momentum` memicu pada ambang gap; strategi
  ini mensyaratkan **persistensi lead** dalam window tertentu dan punya policy
  entry/exit sendiri. Implementasi boleh memakai primitif quote tracking yang
  sudah ada, tetapi perilaku `leadlag` existing tidak boleh berubah.

## 2. Universe and data

- **Symbol-agnostic**: ya. Nama simbol tidak boleh di-hardcode di kode, test,
  atau dokumen. Daftar instrumen berasal dari config/StrategySpec.
- **Venue roles**: satu venue `fast/lead`, satu venue `slow/execution`.
  Venue tambahan hanya boleh menjadi referensi, bukan venue eksekusi.
- **Data**: top-of-book bid/ask kedua venue, timestamp exchange (jika ada) dan
  timestamp terima engine.
- **Kedalaman**: tidak wajib untuk versi pertama. L2 hanya jika nanti terbukti
  menambah edge.
- **Clock**: kedua venue harus memakai basis waktu yang sama; clock skew
  dimonitor. Quote yang lebih tua dari `quote_max_age_ms` tidak boleh memicu
  entry.
- **Data quality**: drop quote out-of-order/duplikat; hitung stale dan gap;
  jangan entry saat data quality gate gagal.

## 3. Regime and session

- **Regime default**: semua sesi yang diizinkan config; entry tetap tunduk pada
  spread/volatility/quote-age gate.
- **Session**: window sesi berasal dari config (bukan hardcode).
- **News/event blackout**: opsional; jika aktif, entry diblokir selama window.
- **Volatility filter**: opsional; jika aktif, entry hanya saat volatilitas
  dalam rentang yang disetujui.
- **Alasan**: lead yang persisten di pasar tipis/berita bisa berubah menjadi
  gap palsu atau toxic fill.

## 4. Entry

Semua nilai di bawah adalah **proposed initial**; operator menetapkan nilai final
di G0. Nilai per instrumen berada di config, bukan di kode.

### 4.1 Trigger

Untuk arah BUY:

- `lead_buy = fast.bid - slow.ask` (mode tradable price), atau mid/mid jika
  `signal_mode=0`.
- `lead_buy >= min_gap_points + spread_slow + commission_points +
  slippage_buffer_points`.

Untuk arah SELL:

- `lead_sell = fast.ask - slow.bid` (mode tradable price).
- `lead_sell >= min_gap_points + spread_slow + commission_points +
  slippage_buffer_points`.

### 4.2 Konfirmasi persistensi

- Lead harus bertahan selama `persist_prints` update fast berturut-turut dalam
  `persist_window_ms`.
- Arah tidak boleh berbalik di dalam window konfirmasi.
- `confidence` = fungsi dari jumlah print persisten dan besar edge; bukan
  probabilitas profit.
- Jika window habis sebelum `persist_prints` terpenuhi, kandidat dibatalkan.

### 4.3 Filter

- `slow` spread <= `max_spread_points`.
- `fast` dan `slow` quote age <= `quote_max_age_ms`.
- Tidak ada entry jika data stale, venue disconnected, atau risk gate menolak.
- Cooldown `min_order_spacing_sec` dan `max_open_positions` berlaku.
- Tidak ada averaging down atau entry balik arah untuk “menutup” loss.

### 4.4 Signal fields

`venue_id`, `side`, `qty`, `reference_price`, `edge_points`, `confidence`,
`signal_px`, `horizon_ms`. `signal_px` adalah harga referensi fast saat sinyal;
dipakai jika `tp_sl_anchor=signal`.

## 5. Exit

Urutan prioritas:

1. **Stop-loss** — selalu boleh dieksekusi; tidak boleh ditahan hold policy atau
   spread-for-close gate.
2. **Time stop / max holding** — menutup posisi jika edge tidak terwujud dalam
   `time_stop_sec`/`max_holding_sec`.
3. **Lead decay** — tutup jika lead mengecil di bawah `lead_decay_points` atau
   persistensi hilang (edge dianggap selesai).
4. **TP/gap** — tutup saat target tercapai; boleh ditahan spread gate.
5. **Regime/session exit** — tutup jika regime/sesi tidak lagi diizinkan.

Aturan:

- TP/SL dapat memakai `tp_sl_anchor=entry|signal`.
- Trailing/breakeven hanya jika diaktifkan; tidak boleh menunda SL.
- Tidak menutup satu kaki hedge di luar policy; strategi ini one-leg, jadi tidak
  ada hedge internal.
- Exit harus tetap jalan saat entry diblokir.

### 5.1 Proposed exit defaults

- `tp_points`: 150
- `sl_points`: 600
- `time_stop_sec`: 60 (0 = off)
- `max_holding_sec`: 120
- `lead_decay_points`: 10
- `protect_sl_from_hold`: on
- `use_exit_spread_gate`: on untuk TP/gap, bukan SL

## 6. Sizing and risk

- **Size mode awal**: fixed (lot dari config).
- **Per-trade risk**: dibatasi risk manager; bukan dihitung ulang oleh strategi.
- **Max open positions**: dari config/risk.
- **Daily loss / drawdown**: dari risk limit global.
- **Per-strategy budget**: ditetapkan operator di G0; strategi tidak boleh
  melewati budget.
- **Portfolio cap**: total exposure dan korelasi antar-strategi ditangani
  `PortfolioAllocator` (fase lanjut).
- **Kill switch**: per strategi dan per venue; kill harus flatten/stop sesuai
  policy, bukan meninggalkan posisi tanpa exit.

## 7. Execution and anti-toxicity

- **Order type awal**: `limit` (opsional `post-only`), bukan market IOC agresif.
- **TTL**: 500 ms; cancel jika tidak fill.
- **Max slippage/deviation**: 20 points (proposed; final di G0).
- **Market fallback**: off pada versi pertama.
- **Child slicing**: hanya jika size melewati ambang; gunakan planner yang ada.
- **Min resting time**: hormati aturan venue; jangan cancel/replace lebih cepat
  dari yang diizinkan.
- **Batas**: cancel/replace ratio, order-to-trade ratio, reject rate, dan
  markout dipantau per venue.
- **Larangan**: quote stuffing, spoofing, mengejar fill di book tipis, atau
  melanggar aturan broker.
- **Markout**: jika fill langsung adverse melewati ambang, strategi di-pause
  atau di-kill sesuai kill criteria.

## 8. Parameters and adaptive bounds

| Parameter | Unit | Default | Min | Max | Mode | Cadence | Evidence |
|---|---|---|---|---|---|---|---|
| `persist_prints` | count | 3 | 1 | 20 | fixed | — | G2 |
| `persist_window_ms` | ms | 250 | 50 | 5000 | fixed | — | G2 |
| `min_gap_points` | points | 50 | 0 | 100000 | fixed | — | G2 |
| `max_spread_points` | points | 150 | 0 | 100000 | fixed | — | G2 |
| `quote_max_age_ms` | ms | 250 | 10 | 5000 | fixed | — | G1 |
| `commission_points` | points | 0 | 0 | 10000 | fixed | — | broker |
| `slippage_buffer_points` | points | 5 | 0 | 10000 | fixed | — | G2 |
| `lead_decay_points` | points | 10 | 0 | 100000 | fixed | — | G2 |
| `tp_points` | points | 150 | 0 | 1e6 | fixed | — | G2 |
| `sl_points` | points | 600 | 0 | 1e6 | fixed | — | G2 |
| `time_stop_sec` | sec | 60 | 0 | 3600 | fixed | — | G2 |
| `max_holding_sec` | sec | 120 | 0 | 86400 | fixed | — | G2 |
| `entry_order_type` | enum | limit | — | — | fixed | — | G3 |
| `ttl_ms` | ms | 500 | 0 | 10000 | fixed | — | G3 |
| `max_slippage_points` | points | 20 | 0 | 10000 | fixed | — | G3 |
| `size_mode` | enum | fixed | — | — | fixed | — | G0 |
| `lot` | lots | 0.01 | min lot | max lot | fixed | — | G0 |

Aturan adaptive:

- Mode awal `fixed`; `bounded`/`regime` hanya setelah bukti G2/G4.
- Adaptasi tidak boleh mengubah risk limit global.
- Setiap perubahan dicatat di telemetry/audit.
- Freeze switch mengembalikan baseline.
- Nilai per instrumen ada di config, bukan di kode/dokumen.

## 9. Failure modes and kill criteria

| Failure | Deteksi | Mitigasi |
|---|---|---|
| False persistence | lead berbalik setelah entry | `persist_prints`, `persist_window_ms`, time stop |
| Latency asymmetry | fast quote terlambat | receive timestamp, quote age, latency metrics |
| Stale/out-of-order quote | quote age/sequence | drop, block entry |
| Clock skew | selisih timestamp | monitor, block jika melewati batas |
| Broker reject/fill mode | reject/fill report | validasi spec, fallback policy |
| Toxic markout | markout 100 ms/1 s negatif | pause/kill, per-venue scorecard |
| Gap reversal | lead mengecil | lead decay exit |
| Venue outage | disconnect/stale | stop entry, exit sesuai policy |
| Config/symbol mapping | `--check-config` | fail closed |

Kill criteria (angka final di G0):

- Daily loss / drawdown melewati batas.
- Markout 1 s memburuk melewati ambang selama window evaluasi.
- Cancel/replace atau order-to-trade melewati batas venue.
- Reject rate melewati ambang.
- Data stale/clock skew berulang.
- Broker warning atau orphan/duplicate order.
- Kill switch manual operator.

Tindakan setelah kill: stop entry, flatten sesuai policy, catat audit, review
sebelum restart.

## 10. Metrics and acceptance

- **Alpha**: net edge after cost, hit rate, PnL, drawdown, capacity.
- **Execution**: markout 100 ms/1 s/10 s, fill rate, slippage,
  cancel/replace, order-to-trade, reject.
- **Risk**: exposure, daily loss, max holding, correlation.
- **Data**: stale, gaps, clock skew, latency.
- **Stability**: restart/recovery, orphan/duplicate.

Ambang acceptance (proposed, disetujui operator di G0):

- Net edge after cost positif pada out-of-sample.
- Markout 1 s tidak lebih buruk dari baseline yang disepakati.
- Fill rate dan cancel/replace berada dalam batas broker.
- Tidak ada orphan/duplicate di G3.
- Demo N hari tanpa insiden kritis.
- Drawdown dan exposure dalam risk budget.

## 11. Backtest and replay

- Dataset: top-of-book kedua venue, timestamp exchange/receive.
- Biaya: spread, komisi, slippage, latency.
- Out-of-sample / walk-forward; regime split.
- Sensitivitas: `persist_prints`, `persist_window_ms`, `min_gap_points`,
  `max_spread_points`, `quote_max_age_ms`.
- Tidak boleh tuning per simbol; parameter diuji lintas instrumen yang
  disetujui.
- Look-ahead check: sinyal hanya memakai quote yang sudah diterima.
- Replay parity: hasil replay harus cocok dengan sample live.
- Batasan backtester: model fill/latency harus realistis; jika tidak, G2 tidak
  lulus.

## 12. Demo and live gates

| Gate | Bukti | Status |
|---|---|---|
| G0 Spec | Dokumen ini disetujui operator | pending |
| G1 Data/replay | Data cukup, replay parity | belum |
| G2 Backtest | Net edge after cost, robust | belum |
| G3 Paper | Tidak ada orphan/duplicate, risk patuh | belum |
| G4 Demo | Fill nyata, markout/toxicity, N hari | belum |
| G5 Limited live | Size kecil, kill switch, rollback | belum |

Tidak ada live sebelum G4 lulus. `N` dan ambang ditetapkan operator.

## 13. Config mapping

- **Strategy id**: `leadlag_persistence` (proposed; unit baru di belakang feature
  flag). `leadlag` existing tidak berubah.
- **Symbol set**: dari config; tidak ada nama simbol di kode.
- **Venue**: `fast_venue_id`, `slow_venue_id` dari provider registry; validasi
  role fast/slow dan dukungan simbol.
- **Per-symbol overrides**: `persist_prints`, `persist_window_ms`,
  `min_gap_points`, `max_spread_points`, `quote_max_age_ms`, `tp_points`,
  `sl_points`, `time_stop_sec`, `max_holding_sec`, `lead_decay_points`,
  `entry_order_type`, `ttl_ms`, `max_slippage_points`.
- **Validasi `--check-config`**: tolak jika venue role salah, parameter di luar
  bounds, `persist_prints < 1`, `persist_window_ms <= 0`, TP/SL negatif, atau
  tidak ada simbol yang dipetakan.
- **Default aman**: jika config tidak lengkap, strategi tidak aktif; jangan
  menebak parameter.

## 14. Open questions

- Apakah timestamp exchange tersedia untuk kedua venue, atau hanya receive time?
- Berapa batas cancel/replace dan order-to-trade dari venue eksekusi?
- Apakah limit/post-only diterima untuk semua instrumen yang disetujui?
- Apakah primitif `LeadLagStrategy` existing cukup, atau perlu class baru?
- Bagaimana policy partial fill dan CancelOnDisconnect?
- Ambang markout dan drawdown final?
- Apakah perlu L2 untuk versi pertama, atau top-of-book cukup?

## 15. Decision log

| Tanggal | Keputusan | Alasan |
|---|---|---|
| 2026-12-10 | Draft v0.1 dibuat; G0 pending | Validasi proses dengan primitif lead-lag yang sudah ada |

## 16. References

- `AGENTS.md` — aturan repo, build/test, contract freeze.
- `docs/architecture.md` — strategy wiring dan execution.
- `docs/runbook.md` — operasi, config, failure modes.
- `include/hft/strategy.hpp` — antarmuka `IStrategy` dan primitif lead-lag.
- `src/strategy/families.cpp` — implementasi lead-lag existing.
- `src/main.cpp` — wiring strategi dan validasi config.
