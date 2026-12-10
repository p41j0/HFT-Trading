# Strategy: Lead-Lag Persistence

Status: Approved (G0); thin slice + UI editor complete; G1 pending
Version: 0.5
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

- `lead_sell = slow.bid - fast.ask` (mode tradable price).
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
| G0 Spec | Dokumen ini disetujui operator | approved 2026-12-10 |
| G1 Data/replay | Data cukup, replay parity | belum |
| G2 Backtest | Net edge after cost, robust | belum |
| G3 Paper | Tidak ada orphan/duplicate, risk patuh | belum |
| G4 Demo | Fill nyata, markout/toxicity, N hari | belum |
| G5 Limited live | Size kecil, kill switch, rollback | belum |

Tidak ada live sebelum G4 lulus. `N` dan ambang ditetapkan operator.

## 13. Config mapping

- **Strategy id**: `leadlag_persistence` (implemented behind
  `leadlag_persistence_enabled`, default false). `leadlag` existing tidak
  berubah.
- **Symbol set**: dari config; tidak ada nama simbol di kode.
- **Venue**: `fast_venue_id`, `slow_venue_id` dari provider registry; validasi
  role fast/slow dan dukungan simbol.
- **Per-symbol overrides**: `persist_prints`, `persist_window_ms`,
  `min_gap_points`, `max_spread_points`, `quote_max_age_ms`,
  `commission_points`, `slippage_buffer_points`, `tp_points`, `sl_points`,
  `close_after_sec`, `lead_decay_points`.
- **Time stop**: thin slice memakai `close_after_sec` sebagai hard time stop
  (default 60 detik untuk unit ini). `time_stop_sec`/`max_holding_sec` belum
  menjadi dua kontrol terpisah; jangan memberi keduanya sampai diputuskan.
- **Execution**: `entry_order_type`, TTL, dan `max_slippage_points` belum
  di-wire khusus untuk unit ini; itu bagian G3, bukan thin slice.
- **Validasi `--check-config`**: tolak jika feature flag off, venue role salah,
  `persist_prints` di luar 1..20, `persist_window_ms` di luar 50..5000,
  `quote_max_age_ms` di luar 10..5000, atau `lead_decay_points` di luar
  0..100000.
- **Default aman**: jika config tidak lengkap, strategi tidak aktif; jangan
  menebak parameter.

## 14. Open questions

- Apakah timestamp exchange tersedia untuk kedua venue, atau hanya receive time?
- Berapa batas cancel/replace dan order-to-trade dari venue eksekusi?
- Apakah limit/post-only diterima untuk semua instrumen yang disetujui?
- Apakah primitif `LeadLagStrategy` existing cukup, atau perlu class baru?
  (Diputuskan: class baru, `leadlag_persistence`.)
- Bagaimana policy partial fill dan CancelOnDisconnect?
- Ambang markout dan drawdown final?
- Apakah perlu L2 untuk versi pertama, atau top-of-book cukup?

## 15. Decision log

| Tanggal | Keputusan | Alasan |
|---|---|---|
| 2026-12-10 | Draft v0.1 dibuat; G0 pending | Validasi proses dengan primitif lead-lag yang sudah ada |
| 2026-12-10 | G0 readiness audit selesai; rekomendasi class baru di belakang flag; G0 tetap pending | `LeadLagStrategy` existing memakai slow prints dan tidak memenuhi spec; `leadlag` juga punya dua wiring yang berbeda |
| 2026-12-10 | G0 approved oleh operator; thin slice `leadlag_persistence` diimplementasikan | Class baru, feature flag default off, config-only, tanpa UI; G1 belum dimulai |
| 2026-12-10 | Rumus sell dikoreksi menjadi `slow.bid - fast.ask` | Lead sell harus positif saat fast lebih rendah dari slow |
| 2026-12-10 | Thin slice selesai: warning exit diperbaiki, RTTI digate, preset backend didukung | Kode siap G1; UI editor dan dataset G1 belum ada |
| 2026-12-10 | UI editor ditambahkan; tipe tetap config-only, feature flag ditampilkan | Parameter LLP dapat diedit lewat runtime override; G1 dataset/replay belum |

## 16. References

- `AGENTS.md` — aturan repo, build/test, contract freeze.
- `docs/architecture.md` — strategy wiring dan execution.
- `docs/runbook.md` — operasi, config, failure modes.
- `include/hft/strategy.hpp` — antarmuka `IStrategy` dan primitif lead-lag.
- `src/strategy/families.cpp` — implementasi lead-lag existing.
- `src/main.cpp` — wiring strategi dan validasi config.

## 17. G0 readiness audit (2026-12-10)

Status: audit selesai (historis). Approval G0 dan thin slice dicatat di §18.
Audit ini memetakan spec ke primitif yang sudah ada dan menandai keputusan yang
diambil operator sebelum thin slice.

### 17.1 Primitive yang tersedia

| Primitive | Lokasi | Yang sudah ada | Gap terhadap spec |
|---|---|---|---|
| `LeadLagStrategy` | `include/hft/strategy.hpp`, `src/strategy/families.cpp` | Fast/slow venue, `confirm_ticks`, spread cap, satu pending signal | Menghitung **slow prints**, bukan fast prints dalam `persist_window_ms`; hanya mid/mid; tanpa quote-age, biaya, `edge_points`, `signal_px`, atau lead-decay exit; `confirm_ticks` di-clamp minimal 2 |
| `MomentumArbitrageStrategy` + `GapEngine` | `include/hft/strategy.hpp`, `src/strategy/gap_engine.cpp` | Mode mid/tradable, spread/commission, freeze/bad-data, fast coefficient, TPS, fast-move gate, `gap_confirm_ms`, `edge_points`, `signal_px`, exit spread gate, momentum exit | Konfirmasi berbasis waktu atau fast-move, bukan N print persisten; tidak punya `lead_decay_points` atau `persist_window_ms` |
| Engine exit | `src/main.cpp` | TP/SL per simbol, `close_after_sec`, close-gap, exit spread gate, `protect_sl_from_hold`, broker bracket/trailing | Tidak ada `max_holding_sec` terpisah dan tidak ada exit “lead decay” |
| Config/preset | `src/main.cpp`, `src/config/strategy_instance.cpp` | `confirm_ticks`, `signal_mode`, `commission_points`, gap-engine keys | Belum ada `persist_prints`, `persist_window_ms`, `lead_decay_points`, `quote_max_age_ms`; allow-list strategi belum memuat id baru |
| UI | `apps/ui/connections_ui.cpp` | Pilihan `momentum/twoleg/multileg/leadlag` | Belum ada entry untuk `leadlag_persistence`; UI belum bisa memilih unit baru |
| Signal | `include/hft/strategy.hpp` | `venue_id`, `side`, `qty`, `reference_price`, `confidence`, `edge_points`, `signal_px` | Tidak ada field `horizon_ms` (spec saat ini memintanya) |
| Telemetry | `src/main.cpp`, journal/metrics | Gap, order/fill, PnL, risk, stale gates | Markout per strategi dan latency scorecard belum terbukti sebagai metrik G0; perlu dipastikan di G1/G4 |

### 17.2 Temuan wiring

1. `leadlag` memiliki dua arti saat ini:
   - `build_preset_engine` membuat `LeadLagStrategy` untuk preset `leadlag`
     (`src/main.cpp` sekitar baris 466).
   - Dispatch config utama memetakan `leadlag` ke `MomentumArbitrageStrategy`
     (`src/main.cpp` sekitar baris 3719).
   Perbedaan ini harus diselesaikan sebelum menambah unit baru; perilaku
   `leadlag` existing tidak boleh berubah tanpa keputusan eksplisit.
2. Allow-list strategi hanya menerima `momentum|twoleg|multileg|leadlag`
   (`src/main.cpp` sekitar baris 2652). `leadlag_persistence` akan ditolak
   `--check-config` sampai allow-list dan dispatch diperbarui.
3. `InstancePreset` hanya menyimpan `confirm_ticks`; field persistence baru
   akan ditolak oleh parser preset kecuali schema/allow-list diperluas.
4. `Signal` sudah punya `edge_points` dan `signal_px`, tetapi tidak punya
   `horizon_ms`; spec harus memilih apakah horizon menjadi parameter strategi
   atau field signal baru.
5. Exit engine sudah menyediakan sebagian besar exit yang dibutuhkan, tetapi
   `max_holding_sec` dan `lead_decay_points` belum ada sebagai kontrol terpisah.

### 17.3 Rekomendasi arsitektur

- Buat unit baru `leadlag_persistence` di belakang feature flag, dengan class
  baru; jangan mengubah semantik `LeadLagStrategy` atau alias `leadlag`.
- Pakai `GapEngine` untuk biaya, spread, quote-health, dan edge yang sudah
  teruji; implementasikan penghitung persistensi fast-print + window di class
  baru, bukan di `GapEngine`.
- Jangan memakai momentum sebagai pengganti persistence: `gap_confirm_ms`
  adalah durasi, sedangkan spec mensyaratkan N print dengan arah yang sama.
- Untuk MVP, gunakan `close_after_sec` yang sudah ada sebagai hard time stop.
  Keputusan apakah `max_holding_sec` menjadi alias atau kontrol baru harus
  diambil di G0 agar tidak ada dua time stop yang bersaing.
- `lead_decay_points` sebaiknya menjadi exit policy eksplisit di class baru;
  jangan disamakan dengan `momentum_reversed()` yang mengukur reversal fast.
- Semua key baru harus masuk ke schema override/preset dan `--check-config`
  secara fail-closed; default strategi tetap nonaktif.

### 17.4 Keputusan operator yang dibutuhkan (G0)

| # | Keputusan | Rekomendasi | Alasan |
|---|---|---|---|
| 1 | Strategy id dan feature flag | `leadlag_persistence`, default off | Tidak mengubah `leadlag` existing; aman untuk rollback |
| 2 | Implementasi | Class baru, reuse `GapEngine` | Menjaga contract freeze dan semantik lama |
| 3 | Arti persistensi | `persist_prints` update fast berturut-turut, arah sama, dalam `persist_window_ms` | Sesuai hipotesis; berbeda dari `confirm_ticks` slow-print |
| 4 | Mode harga | Tradable price; mid hanya jika `signal_mode=0` | Edge harus biaya-nyata, bukan mid teoretis |
| 5 | Data minimum | Top-of-book dua venue + receive timestamp | Cukup untuk G1/G2; L2 ditunda |
| 6 | Exit MVP | TP/SL + hard time stop + lead decay; trailing off | Menutup edge decay tanpa menambah kompleksitas |
| 7 | Time stop | `close_after_sec` sebagai hard stop; tentukan `max_holding_sec` | Menghindari dua kontrol yang tumpang tindih |
| 8 | Quote age | Tambah `quote_max_age_ms` terpisah dari `freeze_ms` | `freeze_ms` adalah health gate, bukan umur quote |
| 9 | Execution | Limit/post-only + TTL + batas slippage | Mengurangi toxic fill; perlu konfirmasi dukungan venue |
| 10 | Risk budget | Max open, daily loss, per-strategy budget | Wajib disetujui operator, bukan diasumsikan agent |
| 11 | Acceptance | Net edge after cost, markout, reject/cancel ratio, N hari demo | Angka final harus dari operator |
| 12 | G1 dataset | Periode, venue, dan jumlah sampel | Menentukan apakah replay parity bisa diuji |

### 17.5 G0 exit criteria

- [x] Operator menyetujui keputusan 1–12 di atas.
- [x] Spec dinaikkan versinya dan status G0 diubah setelah approval.
- [x] Config/schema/test plan untuk thin slice disetujui;
  UI ditunda saat itu dan ditambahkan setelah approval.
- [ ] Rencana G1 (dataset, replay parity, look-ahead check) disetujui.
- [x] Tidak ada kode strategi yang diaktifkan sebelum approval.

Keputusan saat ini: **G0 approved**. Thin slice sudah diimplementasikan dengan
feature flag default off; G1 belum dimulai.

## 18. Thin slice status (2026-12-10)

- Unit baru: `LeadLagPersistenceStrategy` di `include/hft/strategy.hpp` dan
  `src/strategy/families.cpp`.
- Penghitung: hanya update fast yang menaikkan run; arah harus sama; print di
  luar `persist_window_ms` mereset run.
- Filter: spread slow, `quote_max_age_ms`, commission, dan
  `slippage_buffer_points` masuk ke threshold.
- Exit: TP/SL engine yang ada, hard time stop lewat `close_after_sec` (default
  60 detik untuk unit ini), dan `lead_decay_points` lewat hook exit.
- Exit spread gate: TP/gap memakai `exit_spread_ok()`; lead-decay dan hard time
  stop tidak ditahan gate/hold.
- Feature flag: `leadlag_persistence_enabled` default `false`; config dengan
  `engines=leadlag_persistence` ditolak `--check-config` saat flag off.
- Config keys: `persist_prints`, `persist_window_ms`, `quote_max_age_ms`,
  `slippage_buffer_points`, `lead_decay_points`, `close_after_sec`.
- Preset backend sudah mendukung unit ini (parse/serialize/validate +
  `build_preset_engine`).
- UI editor sudah ditambahkan di Strategy Trading: tipe tetap config-only,
  field `Slippage buffer`, `Persist prints`, `Persist window`, `Quote max age`,
  `Lead decay`, TP/SL, time stop, dan status feature flag.
- Operator mengaktifkan lewat config; setelah flag aktif, UI dapat mengedit
  parameter runtime override dan preset dapat dipakai untuk clone/load.
- Test: roadmap suite mencakup persistensi, window reset, stale quote, arah
  sell, lead-decay exit, quote-sebelum-exit, dan spread gate; preset suite
  mencakup round-trip field persistence. `ctest` Release 8/8 hijau.
- G1 berikutnya: dataset, replay parity, look-ahead check. Tidak ada demo/live
  sebelum G3/G4.
