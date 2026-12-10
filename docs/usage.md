# hft-platform — Panduan Penggunaan

Dokumen ini menjelaskan cara memasang, menjalankan, dan mengoperasikan
**hft-platform** (engine C++20 + desktop UI `hft_ui`) untuk latency arbitrage
antar-broker, termasuk semua perkakas pendukung (backtester, benchmark,
compliance, chaos/fuzz, CI).

> **Lingkungan yang sudah LIVE-VERIFIED**: Windows 11, MSVC 2022
> (Visual Studio 17 2022), dua terminal MT5 demo (TradeQuo + IC Markets),
> akun cTrader FIX API demo, dan WSL2 Ubuntu 22.04 untuk build GCC/ASan/DPDK.

---

## 1. Prasyarat

**Windows (engine + UI)**
- Visual Studio 2022 Build Tools (workload C++ desktop) / MSVC 14.4x
- CMake ≥ 3.20 (dipakai dari VS: `.../CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe`)
- Dua terminal MetaTrader 5 yang sudah login manual ke akun demo
- Python 3.10+ (tools: `make_ticks.py`, `chaos_test.py`, `scan_tfx.py`)
- Font `assets/fonts/JetBrainsMono-Regular.ttf` sudah dibundel (fallback Consolas)

**Linux (CI/pengukuran/DPDK)**
- GCC 11+ atau Clang 14+, CMake ≥ 3.20, Python 3
- Opsional: `libdpdk-dev` (build `-DHFT_ENABLE_DPDK=ON`), `clang` (fuzzer)

---

## 2. Build & Test

```bat
cd /d C:\workspace\hft-platform
cmake -S . -B build_release -G "Visual Studio 17 2022" -A x64
cmake --build build_release --config Release
```

Target yang dihasilkan: `hft_mvp.exe` (engine), `hft_ui.exe` (desktop UI),
`hft_tests.exe` (suite inti), `hft_tests_provider.exe` (suite S2 Provider
Registry), `hft_tests_strategy_instance.exe` (suite S3 tab/preset/clone),
`hft_tests_connection_catalogue.exe` (suite S1 catalogue),
`hft_tests_connector_catalogue.exe` (suite S25 connector),
`hft_tests_stop.exe` (acceptance STOP, Windows),
`hft_tests_roadmap.exe` (suite recovery/compliance/risk/strategi baru),
`hft_backtest.exe`, `hft_compliance.exe`, `hft_read_tfx.exe` (arsip .tfx
→ CSV), `hft_bench.exe`.

ONNX opsional: `cmake -S . -B build_release -DHFT_ENABLE_ONNX=ON -Donnxruntime_ROOT=<dir>`.

```bat
build_release\Release\hft_tests.exe          rem jalankan dari REPO ROOT
build_release\Release\hft_tests_provider.exe rem S2 registry + Start gate
build_release\Release\hft_tests_strategy_instance.exe rem S3 tab/preset/clone
build_release\Release\hft_tests_roadmap.exe  rem (models/ relatif CWD)
```

Opsional (Linux):

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
ctest --test-dir build --output-on-failure          # all suites (+ stop_acceptance on Windows)
cmake -S . -B build_san -DHFT_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug
cmake -S . -B build_fuzz -DCMAKE_CXX_COMPILER=clang++ -DHFT_ENABLE_FUZZ=ON
cmake --build build_fuzz --target hft_fuzz_fix
./build_fuzz/hft_fuzz_fix -max_total_time=30 fuzz/corpus
```

CI: `.github/workflows/ci.yml` — Windows MSVC, Linux GCC (build+ctest+bench),
ASan/UBSan, gcovr coverage gate (`tools/coverage_gate.py`, floor 30), chaos EA
scenario, dan libFuzzer 30 dtk.

---

## 3. Mode engine

`"mode"` di config JSON memilih kedua leg:

| mode | leg cepat (fast) | leg lambat / eksekusi (slow) |
|---|---|---|
| `replay` | deterministik `data/*.fix` | replay fixtures |
| `udp` | UDP :20001 | UDP :20002 |
| `dpdk` | `DpdkSource` (Linux, opsional `dpdk_eal_args`) | MT5 EA feeder (TCP) |
| `hftfeed` | hftfeed.com FIX 4.4 (trial **DITUNDA**, belum dijadwalkan) | MT5 EA feeder |
| `cfix` | cTrader FIX API quote (IC Markets) | MT5 EA feeder |
| `cfix-demo` | replay | cFIX quote |
| `twoleg` | MT5 feeder broker A | MT5 feeder broker B + 2 EA executor |

Venue eksekusi (`"order_venue"`): `stub`, `fix` (FIX 4.4), `cfixapi`, `ctrader`,
`ea` (MetaTrader EA bridge; MT5 dan MT4 demo-accepted untuk
attach/quote/fill/PROTECT/STOP, serta hasil PROTECT accept/reject; MT4 juga
partial close dan pending expiry; loopback).

Contoh config siap pakai:
- `config/cfix_multiasset_live.json` — OneLeg cFIX XAUUSD (id 41) — **live-verified**
- `config/twoleg_multi_live.json` — TwoLeg hedge BTCUSD/DOGUSD 2 broker
- `config/backtest_replay.json` — replay untuk backtester
- `config/chaos_replay.json` — skenario chaos (UDP + EA kehilangan REPORT pertama)

### Jenis strategi per simbol

`"<SYM>.engines"` bisa salah satu/lebih dari:
`momentum` (1LEG gap fast vs slow), `meanrev` (deviasi rolling mean),
`ml_alpha` (skorer linear/ONNX), `twoleg` (hedge pair — butuh dua venue),
`breakout` (tembus range), `imbalance` (tebal tipisnya depth),
`leadlag` (lead fast venue harus persist), `rangefade` (fade range),
`microrev` (fade microprice vs mid — butuh depth), `vwaprev` (fade VWAP).

Kunci penting: `point`, `lot`, `min_gap_points`, `max_spread_points`,
`contract_size`, `venue_contract_sizes`, `engines`/`engine_venues` (TwoLeg), `exit_mode`,
`tp_points`/`sl_points`, `combined_target_points`, `leg_tp_points`/
`leg_sl_points`, `pair_confirm_ms`, `pair_tp_money`/`pair_sl_money`,
`hedge_mirror`.

Model biaya (parity WP7, Fase 0): `signal_mode` = 0 (mid/mid) atau 1
(tradable: Buy = fast.bid - slow.ask, Sell = fast.ask - slow.bid);
`commission_points` ditambahkan ke threshold entry bersama spread slow saat ini.
Threshold efektif = `min_gap_points + slow_spread + commission_points`.

S4 Gap Engine (semua opsional; default nonaktif kecuali bad-data struktural 3x):
`gap_auto_shift` = `off|ticks|time|both` dengan `gap_auto_shift_ticks` (100),
`gap_auto_shift_ms` (5000), `gap_auto_shift_method` = `median|bidask` dan
`gap_shift_wait_filled`; shift manual `gap_shift_bid_points`/`gap_shift_ask_points`.
Filter spread `gap_max_fast_spread_points`, `gap_max_slow_spread_points`,
`gap_max_avg_fast_spread_points`, `gap_max_avg_slow_spread_points` (window
`gap_avg_spread_ticks`) plus exit `gap_exit_max_fast_spread_points`/
`gap_exit_max_slow_spread_points` dan rata-rata exit
`gap_exit_max_avg_fast_spread_points`/`gap_exit_max_avg_slow_spread_points`.
Filter momentum: `gap_fast_coef_period`/
`gap_min_fast_coef`, `gap_min_gap_fast_points`/`gap_fast_ticks`, `gap_min_tps`/
`gap_tps_window_ms`, `gap_confirm_ms`/`gap_confirm_points`, `gap_slow_jump_points`/
`gap_slow_jump_ms`/`gap_slow_jump_cooldown_ms`, `gap_bad_data_limit`/
`gap_bad_data_max_spread_points`, `gap_freeze_ms`. Nilai tidak valid = fatal
exit 2 (juga di `--check-config`); password tidak pernah dibaca/dicetak di sini.

S11 Execution Policy per akun (opsional; berlaku untuk order entry dan close):
`exec_magic` (0..4294967295), `exec_comment` (maks 31 karakter ASCII tanpa `|`),
`exec_fill` = `auto|fok|ioc|return`, `exec_deviation_points` (0..10000),
`exec_pending_ttl_ms` (0..86400000; 0 = GTC), `exec_open_type` =
`market|limit|stop|postonly`, `exec_open_offset_points` (integer >= 0).
Semua key menerima override `<SYMBOL>.`. Suffix `POLICY|magic|comment|fill|dev|ttl`
hanya dikirim bila policy dikonfigurasi, jadi engine tanpa policy tetap memakai
wire ORDER lama (EA lama aman). `exec_close_type` hanya menerima `market`:
pending order berlawanan arah membuka posisi baru di akun hedging, bukan close
(EA selalu menutup lewat close-by-position; varian Close Limit/Stop/TP/SL
WP7 dipetakan ke `exit_mode` tpsl/combined_gap/at_mean plus bracket broker
`broker_tp_sl_enabled`, bukan ke tipe order close). `exec_placed` menerima
`expert|auto|any` (MT5 selalu melaporkan Expert; `manual` tidak dapat
diproduksi oleh terminal dan ditolak). `exec_ignore_wrong_side` harus 0 karena
entry hanya dikirim saat flat — struktur mesin sudah menjamin tidak ada
wrong-side entry (pair locked/multi-leg menahan sinyal, momen-tum dibatasi
`max_open_positions`), jadi flag WP7 IgnoreSignalWrongSide jadi no-op yang
divalidasi, bukan dinonaktifkan diam-diam. Untuk mode momentum yang sadar
posisi (position-aware), aktifkan `momentum_position_aware` (per simbol atau
global; non-nol = on): sinyal berlawanan arah saat ada posisi ter-redam
daripada membalik buku diam-diam, stack searah tetap diizinkan sampai
`max_open_positions`, dan exit tpsl menutup posisi pada targetnya sendiri
(`dev_metric` strategi melaporkan jarak mark-vs-entry). Default tetap
perilaku legacy membalik pada sinyal berlawanan. Fungsi S11 lainnya aktif:
Open Market/Limit/Stop/PostOnly + offset (`exec_open_type`/
`exec_open_offset_points`), PendingLifetime (`exec_pending_ttl_ms` ->
`ORDER_TIME_SPECIFIED` di EA; watchdog engine tetap 5 s), Fill
FOK/IOC/RETURN/AUTO dengan validasi SPEC broker dan fallback Auto pada close,
Magic/Comment/Deviation di-wire POLICY. Compile ulang EA sekali agar parser
POLICY aktif. `--check-config` mencetak baris `exec <SYM>` efektif (tanpa
password).

Broker symbol spec (S12, MT5 EA): setelah tiap EA attach, engine mengirim
`SPEC|<symbol>`. EA menjawab
`SPEC|<symbol>|<digits>|<point>|<min_lots>|<max_lots>|<lot_step>|<stops>|<freeze>|<fok,ioc,return,boc|->`
(stops/freeze dalam points) atau `SPECERR|<symbol>|<alasan>`. Engine mencetak
`SPEC  [<engine>] ...` dan memakai min/max/step terminal untuk sizing S12;
setiap lot ORDER juga divalidasi terhadap grid itu oleh executor. Bila
`exec_fill` eksplisit tidak ada di mask broker, entry baru diblokir (exit
tetap jalan dengan fallback Auto agar risiko tidak terjebak). Bila `point`
broker berbeda dari config, engine hanya memberi `WARN` dan gap/SL tetap
memakai `point` config yang sudah di-review. Follower fan-out juga ditanya dan
lot mirror-nya dibulatkan ke grid follower masing-masing. EA lama yang tidak
menjawab `SPEC` tetap memakai nilai `volume_*` di config. Compile ulang EA sekali
(bersamaan dengan dukungan POLICY S11).

PairSpec TwoLeg (S13): `pair_confirm_ms` (0..600000, default `0`) menunda entry
sampai kaki murah yang **sama** bertahan di atas `min_gap_points` selama waktu
itu. Rotasi ke leg murah lainnya atau hilangnya gap me-reset timer; timer
memakai tick yang memicu evaluasi, bukan quote lawan yang lebih tua.
`pair_tp_money`/`pair_sl_money` (account currency, default `0` = off) mengukur
P&L unrealized gabungan **kedua** kaki pada mark terakhir masing-masing venue.
TP menutup pair saat P&L `>= pair_tp_money`; SL saat P&L `<= -pair_sl_money`.
Money SL adalah floor keras: tidak menunggu leg `pair_armed`, dan tidak digeser
oleh `smart_close_adjust_tpsl`. Ia tetap menghormati MinOrderTime / Randomized
Closure, close-retry setelah broker menolak, dan close yang masih in-flight.
Nilai eksplisit yang bukan angka atau negatif = fatal exit `2`, juga divalidasi
atau dicetak di `--check-config` sebagai baris
`pair <SYM>: confirm=...ms moneyTP=... moneySL=...`.

Slot/grid/basket PairSpec (S13, TwoLeg klasik): `pair_slots` (integer 1..8,
default 1) mengizinkan N pair live per simbol — buku slot disimpan di
strategi, dikunci oleh id order utama, dan tiap slot keluar pada combined-gap
miliknya sendiri. `pair_slot_wait_ms` (0..600000, default 0) adalah
WaitBeforeNewSlot: sinyal baru ditahan selama itu sejak pembukaan slot
sebelumnya (timer dicap tick evaluasi). `pair_slot_dd_points` (0..1e9,
default 0 = off) adalah DrawdownPerSlot: penurunan combined points slot dari
puncaknya yang memaksa penutupan slot itu saja dan melatch pemblokiran slot
baru sampai restart (exit terbuka tetap berjalan). Semua key menerima
override `<SYMBOL>.`; nilai tidak valid = fatal exit 2 dan tercantum di baris
`pair <SYM>: ... slots=... wait=...ms slotDD=...pt` pada `--check-config`.
Recovery mengadopsi ulang setiap pair berjurnal sebagai slot tersendiri.
Satu pair tetap memakai dua slot `max_open_positions` dan dua tiket broker;
`pair_slots=1` + wait 0 + dd 0 mempertahankan perilaku lama persis. Tidak ada
martingale atau averaging-down: ukuran slot tetap lot config. Exit adalah
basket exit: menutup satu kaki menutup twin-nya pada pass yang sama.
`close_all_positions` tetap menutup **semua** tiket pada engine itu karena
akun hedging dapat membawa tiket manual/orphan/hasil recovery; pembersihan
itu adalah pengaman, bukan mode entry grid.

Proteksi eksekusi (Fase 0; latch sampai engine restart, exit tetap jalan):
`exec_guard_enabled`, `exec_guard_threshold_ms`, `exec_guard_max_total`,
`exec_guard_max_consecutive` (pause entry bila fill lambat);
`slip_guard_enabled`, `slip_guard_points`, `slip_guard_max_total`,
`slip_guard_max_consecutive` (pause entry bila slippage adverse melebihi budget).
Metrik: `hft_exec_guard_trips_total`, `hft_slip_guard_trips_total`,
`hft_exec_guard_blocked`, `hft_slip_guard_blocked`.

Session Control (S7, default off): `session_initial_balance_pt` > 0 dan
`session_max_drawdown_pct` > 0 mengaktifkan gate; `pct > 0` membutuhkan
initial > 0, sedangkan `0/0` = off. Keduanya dihitung dalam **poin harga**,
bukan uang, dan dapat
di-override per simbol (`<SYM>.session_*`). Session equity =
`initial_balance_pt + closed profit + floating profit` dalam poin; threshold
mengikuti puncak: `peak - peak * pct/100`. Bila equity `<=` threshold, semua
**entry baru** untuk simbol tersebut terkunci sampai engine restart —
exit/TP/SL, smart close, hold policy, dan emergency close tetap berjalan.
Nilai yang bukan angka, `pct` di luar 0..100, atau `pct > 0` dengan
`initial = 0` = fatal exit `2` (bukan blokir diam-diam); `0/0` = off.
Posisi yang ditutup sebagian menyisakan floating poin sebanding lot tersisa.
Metrik: `hft_session_dd_trips_total`, `hft_session_dd_blocked`.

Execution Control external provider (S5, default off; **akun test nyata**):
`exec_probe_enabled: 1`, `exec_probe_port`, `exec_probe_symbol` (kosong =
simbol pertama), `exec_probe_lot` (minimal `0.01`), `exec_probe_threshold_ms`,
`exec_probe_period_sec` (1..3600), `exec_probe_timeout_ms` (>= threshold,
<= period) dan `exec_probe_magic`. Engine membuka listener EA terpisah pada
`exec_probe_port`; setiap periode EA tersebut diminta membuka **Buy market
order** minimum lalu menutupnya segera. Waktu `open` dan `close`
dibandingkan dengan threshold; yang lebih lambat menentukan blokir. Bila lambat,
EA offline, atau link hilang saat order belum terkonfirmasi, entry baru pause
(fail closed); probe cepat berikutnya membuka entry lagi otomatis.
`exec_probe_enabled` dan
`exec_guard_enabled` (own-trades) saling eksklusif — pakai salah satu.
Order probe tidak masuk keeper/risk/journal/compliance/fan-out strategi, dan
port-nya ditolak bila bentrok dengan listener lain. Timeout/reject berulang
yang membuat posisi test tidak terkonfirmasi men-latch `AMBIGUOUS` sampai
restart: periksa akun test secara manual, jangan biarkan posisi terbuka.
Metrik: `hft_exec_probe_runs_total`, `hft_exec_probe_slow_total`,
`hft_exec_probe_failures_total`, `hft_exec_probe_blocked`,
`hft_exec_probe_ready`, `hft_exec_probe_open_ms`, `hft_exec_probe_close_ms`.

Masking holding time: `min_hold_sec` (MinOrderTime) +
`random_close_from_sec`/`random_close_to_sec` (Randomized Closure). Exit untuk
engine tersebut (TP/SL, reverse gap, timer, forced close) menunggu deadline
tersebut; posisi bertumpuk menunggu fill terbaru. Semua kunci menerima override
`<SYMBOL>.<kunci>`.

Fitur eksekusi baru (opsional, default off):
`entry_order_type` = `market|limit|stop|postonly` + `entry_limit_offset_points`;
`algo_execution` = `twap|vwap` + `algo_slices`, `algo_interval_ms`,
`algo_min_qty_micro` (0.01 lot = 1 micro-lot);
`use_microprice`: true;
`sor_enabled`, `sor_venues`, `sor_split_tolerance_points`,
`sor_latency_penalty_points`;
`extra_ea_ports`/`extra_feed_ports` (venue 4,5,...), `fanout_ea_ports`/
`fanout_multipliers`;
risk: `max_drawdown_pct`, `max_vol_points`, `max_notional`,
`account_leverage`, `max_margin`;
compliance/recovery: `compliance_path`, `compliance_retention_days`,
`compliance_anchor_path`, `compliance_anchor_public_key`,
`compliance_anchor_every`, `venue_stats_path`, `report_rate_limit_per_sec`,
`fix_gap_timeout_ms`, `journal_orders_path`, `heartbeat_path`,
`max_clock_offset_ms`, `emergency_reconciler_sec` (default `5`, `0` = off) dan
`emergency_resume_sec` (default `60`).

Smart Close (S10, default off): `smart_close_enabled` menutup leg/pair segera
bila slippage entry yang merugikan mencapai `smart_close_slippage_pct`
(default `80`) persen dari edge sinyal. `smart_close_adjust_tpsl` (default
`true`) mengukur TP/SL dari harga fill, sehingga slippage tidak dibebankan dua
kali (TP menyusut, SL melebar sebesar slippage).

Volume management (S12, default fixed `lot`): `volume_risk_pct` menghitung lot
dari `account_equity * risk% / (sl_points * nilai per point per lot)`;
`volume_equity_divider` menghitung `equity / divider`. Keduanya diisi `0` untuk
memakai lot tetap; jangan mengisi keduanya sekaligus. `account_equity` adalah
saldo acuan saat start (engine menambahkan P&L sesi berjalan ke equity), wajib
> 0 bila memakai risk%/divider. Hasil selalu dibulatkan **turun** ke
`volume_step_lots` (alias `lot_step`) lalu dijepit oleh `volume_min_lots` /
`volume_max_lots` (alias `min_lot` / `max_volume`). Nilai `volume_*` ini adalah
fallback: setelah EA menjawab `SPEC`, sizing dan validasi ORDER memakai grid
terminal yang sebenarnya (lihat paragraf Broker symbol spec S12).
`ntrades` (1..20) memecah
satu entry single-leg menjadi N order paralel pada grid lot yang sama dengan
jumlah tepat; entry TwoLeg tetap satu pair per sinyal (stacking lewat
`max_open_positions`), dan slice TWAP/VWAP atau rute SOR tidak dipecah lagi.
`--check-config` mencetak mode/equity/grid/ntrades efektif.

Trace per-provider (S20, default off): `trace_enabled: 1` menulis ke
`trace_dir` (default `state/trace`) sebuah `settings_<session>.xml` tanpa
password/token, satu `<provider>.ticks` binary per venue (header `HFTTICK1`
+ versi + venue, lalu record `TickRecord` 64 byte), dan `db_<engine>.csv`
untuk event SEND/REPORT. `trace_quotes_csv: 1` menambah `qu_<provider>.csv`
per update quote. `summary_trades.csv` berisi Trades Discovery per engine:
orders, fills, rejects, avg fill ms, fast-fill %, closed, win %, fast closed,
win < 1 s %, `fast_loss_pct` (fast losers / closes under 1 s), `toxic_pct`
(fast losers / all closes), avg hold ms. `toxic_pct` sengaja memakai semua
close sebagai penyebut: nilainya naik hanya bila frekuensi close cepat yang
rugi ikut naik, bukan bila loss lambat bertambah. `fast_loss_pct` mengukur
kualitas close cepat itu sendiri dan bernilai 0 bila tidak ada close di bawah
1 s atau tidak ada yang rugi; cek `fast_closed` untuk membedakan keduanya.
`summary_feed.csv` berisi Feed Speed Compare per pasangan provider:
samples, a_lead, b_lead, avg/last
`a_minus_b_us`; `summary.txt` adalah ringkasan yang mudah dibaca. Pasangan
feed memakai **jam receive host yang sama** (bukan exchange), jadi skew jam
antar broker tidak membalik hasil; delta positif berarti A datang setelah B
(B memimpin). `trace_feed_window_ms` (default `250`) membatasi pasangan update
yang dianggap sebanding. Ringkasan di-refresh tiap 30 detik dan saat engine
berhenti; semua file trace ada di luar repo bila `trace_dir` diarahkan ke
`%LOCALAPPDATA%`.

Broker-side Real TP/SL (S8, MT5/MT4 EA, default off): `broker_tp_sl_enabled: 1`
(atau `true`) memasang bracket SL/TP absolut pada setiap tiket **single-leg**
yang terisi, memakai `tp_points`/`sl_points` + `broker_tp_pad_points`/
`broker_sl_pad_points`. `breakeven_points` memindahkan SL ke harga fill,
`trailing_points` mengikuti harga terbaik dengan jarak itu, dan
`trailing_step_points` adalah perbaikan minimum agar tidak spam. Update dibatasi
`protect_throttle_ms` (default `250`). Level yang dicatat engine adalah level
yang **benar-benar dipasang** terminal (jawaban `PROTECTED`), bukan yang diminta:
broker meng-clamp SL/TP ke `stops_level`-nya. Request dengan level yang sama
tidak dikirim ulang, jadi clamp tidak menyebabkan banjir `OrderModify`.
Entry TwoLeg sengaja tidak diberi bracket per-leg: exit gabungan menutup kedua
kaki sebagai satu unit, jadi SL/TP salah satu kaki bisa meninggalkan kaki lain
telanjang. TP/SL internal engine tetap menjadi jalur cepat; bracket broker
adalah pengaman bila engine berhenti atau macet.

Provider Registry (S2, Start fail-closed): engine tidak lagi menyimpan peran
provider sebagai id venue global. Setiap venue aktif menjadi handle `Provider`
stabil dengan `ProviderSpec{role, venue_id, connector_type, symbol_map,
exec_policy}` dan state quote per simbol. Role: `FAST` (acuan momentum/lead-lag),
`SIGNAL` (acuan referensi tambahan), `SLOW` (venue eksekusi), dan `BACKTEST`
(metadata replay; tidak pernah ikut gate Start). Roster boleh dideklarasikan
eksplisit lewat CSV `providers`:

```json
"providers": "FAST:1,SIGNAL:4,SLOW:2,BACKTEST:9",
"provider.1.name": "LMAX-cFIX",
"provider.1.connector": "cfix",
"provider.1.symbol_map": "XAUUSD=XAUUSDs",
"provider.1.exec_policy": "reference",
"provider.1.symbols": "XAUUSDs",
"provider.4.name": "SignalFeed",
"provider.4.connector": "tcp",
"provider.4.exec_policy": "reference",
"provider.4.symbols": "*",
"provider.2.name": "QuoDemo",
"provider.2.connector": "mt5-ea",
"provider.2.exec_policy": "ea",
"provider.9.name": "ReplaySweep"
```

`providers` kosong = role diturunkan dari key legacy: `fast_venue_id`,
`fast_venues`, `signal_venues`, `slow_venue_id`, `legb_venue_id` (hanya mode
`twoleg`), `<SYM>.engine_venues`, `multileg_venues`, dan `hidden_*_venue`.
Daftar eksplisit tidak boleh bertentangan dengan role aktif; FAST/SIGNAL wajib
punya feed; SLOW wajib punya route eksekusi EA (kecuali order venue non-EA yang
dikirim dari sesi order pusat). `provider.<id>.symbols` default semua simbol
`symbols`; wildcard `*` harus berdiri sendiri. Metadata ini tidak pernah memuat
password atau kredensial.

Start adalah gerbang entry baru, bukan gerbang recovery/exit: `SYSTEM ready`
boleh tercapai dan AUDIT/flatten darurat tetap berjalan, tetapi entry baru
menunggu sampai **setiap provider live sudah quote untuk setiap simbol yang
dilayani**. BACKTEST diabaikan. Saat menunggu log mencetak baris berikut tiap
5 detik, lalu satu baris saat siap:

```
START providers waiting: SLOW:2(QuoDemo / XAUUSDs)
START providers ready: 3 live provider(s) quoted
SYSTEM  entries ENABLED
```

Batas role: FAST maksimum 5, SIGNAL maksimum 1, SLOW maksimum 8 (S14
MultiLeg), BACKTEST maksimum 16, total 32, dan minimal 1 SLOW. Proses TwoLeg
murni boleh tanpa FAST; proses satu-leg boleh tanpa SIGNAL. `providers`
malformed, role bentrok, venue tanpa feed/route, simbol asing, atau wildcard
campuran adalah fatal saat start (exit 2). `--check-config` mencetak
`provider reg: ...` lalu satu baris `provider   : ROLE vID name connector=...
policy=... map=... symbols=...` per handle, sehingga roster dapat diverifikasi
tanpa membuka socket. Status runtime diekspos sebagai `hft_provider_total`,
`hft_provider_quoted`, dan `hft_provider_ready`.

Verifikasi S2 saat ini offline: build Release, suite
`hft_tests_provider.exe`, matriks `--check-config` seluruh config contoh,
replay dua provider, dan replay dengan satu feed provider dihilangkan (tidak
ada `OPEN`). Acceptance dengan feed/MT5/broker hidup menunggu market buka dan
belum diklaim.

Strategy Instance / tab runtime (S3): satu proses sekarang memiliki N tab
independen. Setiap tab adalah `SymbolEngine` dengan nama stabil
`<SYMBOL>/<GROUP>` (`EURUSD/A`, `EURUSD/B`, ...), state eksplisit, dan buku P&L
sendiri. State:

- `running`: entry baru boleh, exit/recovery tetap jalan.
- `paused`: operator hold. Exit posisi terbuka tetap dikelola, tetapi signal
  baru dibuang dan tidak dihitung.
- `stopped`: tab berhenti mencari entry. Exit posisi terbuka tetap dikelola;
  flatten adalah aksi terpisah agar stop tidak pernah meninggalkan pair
  setengah tertutup.

Transisi hanya lewat aksi yang jelas: `start` dari `stopped`, `pause` dari
`running`, `resume` dari `paused`, `stop` dari `running|paused`. `start` pada
tab paused ditolak (gunakan resume), sehingga status tidak pernah melompat
implisit. Command UI `START/STOP` sekarang menulis state tab; `PAUSE/RESUME`
dengan nama engine menargetkan tab itu, sedangkan `PAUSE/RESUME` kosong tetap
menjadi gate global lama (probe/recovery/exit tidak terpengaruh). Untuk pair
(`twoleg`, hidden, multi-leg dengan simbol sama) satu `START`/`STOP` diarahkan
ke satu leg dan engine menerapkannya ke **semua leg pasangan** — sama seperti
tombol OneLeg. Log: `UI    START XAUUSD/A (pair, 2 legs)`; Pause/Resume tetap
per-tab. Dibuktikan acceptance `hft_tests_pair_start` (ctest
`pair_start_acceptance`): satu perintah mengubah state kedua leg di bridge v3,
3x beruntun tanpa flake.

Tiap tab memiliki counter `signals`, `orders`, `fills`, `closes`, P&L
`realized_points`, `floating_points`, `realized_currency`, `floating_currency`,
mark price, dan link scheduler (`global` atau profil bernama) beserta state
jadwal zona terpilih. P&L tetap
memakai integer exact `PositionKeeper` (bukan float akuntansi baru); snapshot
tab hanya menyalin hasilnya secara konsisten untuk observability.

Preset flat JSON, tanpa kredensial:

```json
"preset_dir": "state/presets",
"preset_autoload": true,
"preset_autosave": true,
"max_instances": 8
```

`max_instances` 1..32 dan menghitung base tab dari config + clone. Setiap file
`state/presets/EURUSD_A.preset` memuat `schema`, `instance`, `strategy`, `symbol`,
`group`, `scheduler` (`global` atau id profil), `state`, venue fast/slow/legb/trade,
daftar referensi,
`point_px`, gap/spread/lot, exit, TP/SL pair, window/confirm/band, dan
`model_path` (ml_alpha). Nama file wajib cocok dengan `instance`; file yang
tidak cocok, simbol yang tidak ada di `symbols`, duplikat instance, file > 64
KiB, field asing, atau key mirip kredensial (`password`, `secret`, `token`,
`api_key`, ...) diabaikan dengan `WARN`, bukan dieksekusi. Tidak ada nilai
kredensial yang pernah dicetak.

Dua jenis pemuatan:

- Base tab sudah ada di roster config. File preset dengan `instance` yang sama
  hanya memulihkan lifecycle (`running|paused|stopped`); endpoint dan engine
  list tetap milik config. Ini yang membuat tab yang di-Stop tetap Stop setelah
  restart, tanpa mengubah config repo.
- Nama `instance` yang tidak ada di roster config dimuat sebagai tab
  tambahan. Seluruh parameter preset dipakai, tetapi tab **selalu mulai
  stopped**; operator menekan Start. Pair strategy (`twoleg`, `hidden`,
  `multileg`) tidak dapat di-clone sebagai tab karena pair book dan handshake
  sibling dimiliki proses/engine pasangan; file semacam itu menghasilkan WARN.

Save/load memakai validate-fail-closed: tulis ke `<file>.tmp`, baca ulang dan
bandingkan, lalu rename. Preset yang invalid tidak pernah menimpa file terakhir
yang valid. `--check-config` mencetak `instance : dir=... autoload=... max=...
found=N` dan satu baris `preset : NAME STRATEGY SYMBOL vID state=...` untuk tiap
file yang ditemukan,
tanpa membuka socket. Saat runtime, base tab menulis preset saat Start/Stop/
Pause/Resume dan saat shutdown; tab clone juga ditulis ulang saat shutdown agar
state terbarunya tidak hilang.

Runtime, `hft_ui_bridge_v3` (mapping terpisah; `hft_ui_bridge_v2` dan
`hft_ui_meta_v1` tetap frozen) membawa 32 baris tab dan ring 256 command:
Start/Stop/Pause/Resume, Save preset, Load preset, Clone, dan Flatten per tab.
Transisi state sama persis dengan aturan di atas. `Save` menulis ke path kanonik
`<preset_dir>/<nama>.preset`; `Load` hanya menerima nama file (tanpa path),
preset harus bernama tab, simbol, dan strategy yang sama, dan tab harus
**stopped, flat, tanpa order in-flight, serta tanpa riwayat fill/close/P&L**.
Pair/hidden engine dan tab online-learning (`ml_alpha`) menolak Load. Bila lolos,
strategy dibangun ulang di slot yang sama dan scheduler dipindahkan ke strategy
baru; bila tidak, command ditolak dengan pesan + audit dan tab tidak berubah.
Untuk mengubah parameter tab yang sudah punya riwayat, gunakan `Clone` (tab baru
selalu **stopped**). Blob v3 juga membawa equity/session profit; `account_equity`
adalah estimasi `cfg.account_equity + session P&L`, broker tetap sumber kebenaran.

Verifikasi S3 saat ini offline: suite `hft_tests_strategy_instance.exe` (termasuk
roundtrip publisher/controls/reader v3, truncation string, dan absence mapping),
replay tab base stopped/running, dan uji bridge proses kedua: Pause
dipublikasikan sebagai state `paused`, Clone `EURUSD/C` selalu lahir **stopped**,
Load preset kanonik pada tab stopped/flat berhasil, sedangkan Load ditolak saat
tab running. Penolakan file kredensial/oversize/nama salah/simbol asing, penolakan
clone pair, dan cap `max_instances` juga dicek. Panel **STRATEGY TABS** di
Processors (`hft_ui`) sekarang membaca bridge v3 dan menampilkan status light,
equity estimasi, session P&L, signal/order/fill/close per tab, serta tombol
Start/Pause/Resume/Stop, Save preset, Load preset, Clone, dan Flatten tab dengan
arm 5 s. Observer tetap read-only dan snapshot v3 yang stale menonaktifkan
tombol tanpa menyembunyikan tabel. Acceptance demo MT4 + cFIX + EA bridge
dijalankan 2026-12-03 (attach/quote/fill/PROTECT/STOP); akun live tetap belum
diklaim.

Multi provider / OneLegMulti (S16, single-leg): `fast_venues` menerima CSV id
venue FAST referensi tambahan (venue utama `fast_venue_id` selalu ikut);
`signal_venues` menerima CSV id provider SIGNAL yang hanya menyegarkan acuan
harga/gap dan **tidak pernah** menjadi venue eksekusi. Eksekusi tetap di
`slow_venue_id`. Gate staleness memerlukan semua venue eksekusi segar + minimal
satu provider referensi segar. Venue `4,5,...` dipetakan ke `extra_feed_ports`
(feed referensi tetap dibuka walau tidak ada `extra_ea_ports` pada slot itu);
venue `slow_venue_id`/legB ditolak sebagai referensi, dan kedua kunci ini ditolak
di mode `twoleg`. `fast_venues` memperluas role FAST; `signal_venues` adalah
role SIGNAL terpisah dan tidak lagi ikut masuk ke daftar FAST. `--check-config`
mencetak `references: fast=... signal=... exec=...`.

MultiLegSpread (S14, N broker): `<SYM>.multileg_venues` berisi >= 3 venue id;
`<SYM>.engines` harus berisi satu `twoleg` per venue dan
`<SYM>.engine_venues` daftar id yang sama. Tiap venue wajib punya route EA +
feed (`ea_port`/`ea_port_b`, atau `extra_ea_ports`/`extra_feed_ports` untuk
venue 4+). Strategi memilih ask termurah dan bid terkaya dari seluruh N-book,
lalu BUY di venue murah + mirror SELL di venue kaya; hanya satu pair per simbol.
Keluar memakai `combined_target_points` seperti TwoLeg. Opsional:
`<SYM>.multileg_multipliers` (CSV, mis. `1,1,0.1`) untuk menormalkan provider
yang beda satuan harga, dan `<SYM>.multileg_confirm_ms` (persistence
confirmation) agar pair yang sama harus bertahan di atas threshold sebelum
entry. `--check-config` mencetak baris `multileg: ... venues=... confirm=...`.
`pair_tp_money`/`pair_sl_money` juga berlaku pada S14; basket money exit dihitung
dari P&L gabungan kedua kaki yang benar-benar terisi.

Ekonomi per-venue (S14): `<SYM>.contract_size` adalah default satuan per 1.00
lot. `<SYM>.venue_contract_sizes` (mis. `"2:100,3:100,4:100,5:100"`) menimpa
nilai itu per broker; peta global `venue_contract_sizes` berlaku sebagai
fallback. Tiap engine memakai kontrak venuenya sendiri untuk P&L, sizing volume,
margin, dan notional. `point` adalah unit strategi, bukan point broker:
XAUUSD 3 digit tetap `point: 0.01`, jadi USD per strategy-point/lot tetap
`contract * point` dan point broker 0.001 hanya 1/10 dari itu. Jangan
menggelembungkan `contract_size` agar point broker terlihat sama; itu ikut
menggelembungkan P&L yang dilaporkan. Saat SPEC, engine mencetak `ECON` berisi
USD/strategy-point dan USD/broker-point.

OneLegHidden (S15, 2 slow + 1 fast): `<SYM>.engines` tepat `hidden,hidden`;
`engine_venues` tepat dua slow broker; venue FAST referensi ditentukan
`hidden_fast_venue` (default `fast_venue_id`), primary/hedge lewat
`hidden_primary_venue`/`hidden_hedge_venue`. Ketiganya harus beda dan tersedia
di mode `twoleg` (FAST boleh dari `extra_feed_ports`). Selisih fast vs primary
memicu entry bersamaan: primary sesuai arah sinyal, hedge berlawanan. Setelah
`hidden_release_ms` (default `1000`) hedge ditutup; primary baru berjalan dengan
exit `tpsl` biasa setelah broker mengonfirmasi hedge flat. S8/S10/SOR/NTrades
sengaja tidak dipakai pada pair hidden;
engine menjamin hedge ditutup bila primary flat lebih dulu dan sebaliknya.

Sertifikasi live S24/S25 (2026-12-02):
- **S24 TLS**: harness baru `hft_tls_probe` (`tools/tls_probe.cpp`) melakukan
  handshake TLS 1.2 + validasi sertifikat (mbedTLS, VERIFY_REQUIRED,
  CA-bundle repo) terhadap endpoint mana pun, lalu opsi Logon FIX dengan
  554/925 selalu di-redaksi. Live test: `hft_tls_probe demo.cfixapi.com 5211`
  -> `TLS OK ... certificate validated` (exit 0) pada port TLS produksi cFIX;
  varian `--logon` dengan password sengaja salah menjaga sesi terbuka tanpa
  reply dalam 4 s (server menahan logon invalid, bukan fallback plain-TCP).
  **Logon aplikasi dengan kredensial asli terverifikasi live** (2026-12-02):
  profil `cFIX-Demo` dialihkan ke Use TLS (port 5211) lewat UI, engine
  dijalankan lewat START TRADING, dan log sesi mencatat
  `TLS connected demo.cfixapi.com:5211 - logon sent` -> `logon ack ... -
  subscribing` -> `subscribed 1/1 symbols` + `quote flow 35=W` mengalir di
  atas TLS (UI menampilkan ENGINE LIVE, FAST cFIX ok). CATATAN infra:
  jalur CA-bundle default `third_party/ca-bundle.crt` relatif terhadap CWD
  engine; `tls_mbedtls.cpp` kini mencoba fallback
  `../../third_party/ca-bundle.crt` dan
  `../../../third_party/ca-bundle.crt` agar engine yang diluncurkan UI dari
  `build_release/Release` menemukan bundle tanpa env `HFT_CA_BUNDLE`.
  `--check-config` tetap menolak versi selain TLS12.
- **S25 native bridges**: bukti live terbaru dari run entry-enabled XAUUSDs
  (TradeQuo MT5-A): feeder `tcp :20003 connected`, executor EA
  `:21003 EA client connected`, 50 EXEC FILLED di atas wire MT5 EA, jurnal
  compliance ber-hash tumbuh (207 KB), dan S20 `.ticks` per venue terekam —
  rantai logon/quote/order/fill MT5 EA terverifikasi end-to-end pada akun
  demo. MT4 juga demo-accepted pada 2026-12-03 untuk
  attach/quote/fill/PROTECT/STOP, partial close, pending expiry dan
  PROTECT accept/reject (Exness-Trial9, XAUUSD). Venue non-native
  (FIX 4.4 lain, crypto, ITCH, cTrader OpenAPI) tetap `template`/offline dan
  belum disertifikasi.

Sertifikasi MT5 EA (2026-12-03, dua terminal demo, protokol langsung tanpa
engine): ICMarketsSC-Demo `53078608` (`21004`, XAUUSD) dan TradeQuo-Demo
`105762` (`21003`, XAUUSDs) menjawab `SPEC` dengan spec terminal asli,
menolak bracket mustahil dengan `PROTECTFAIL ... 10016`, menerima bracket
wajar dengan `PROTECTED`, menjawab ulang request identik, dan menutup posisi
dengan `FILLED`. Defect yang ditemukan dan diperbaiki: `HandleCommand()` MT5
tidak pernah men-dispatch baris `PROTECT`, sehingga `HandleProtect()` tidak
terjangkau dan engine tidak pernah menerima outcome. Detail ada di
`connectors/mt5/README.md`.

Runbook sertifikasi venue non-native (jalankan bila venue benar-benar
diadopsi; setiap tahap punya gate exit-code yang jelas):
1. **Template → wire adapter**: implementasikan
   `IMarketDataSource`/`IOrderVenue` untuk venue itu di `src/market_data/`
   atau `src/execution/`, daftarkan di provider registry (S2) dengan
   `connector_type` baru, dan tambahkan constructor-flag di config. Unit
   test codec harus lulus sebelum koneksi pertama.
2. **Sertifikasi TLS/transport** (bila berlaku):
   `hft_tls_probe <host> <port>` harus mengembalikan exit 0
   (`TLS OK ... certificate validated`) sebelum kredensial disentuh.
3. **Sertifikasi logon**: jalankan `hft_tls_probe --logon ...` dengan
   kredensial uji dari env var; gate = `LOGON OK` (exit 0). Log per sesi
   tetap ke `fix_log_dir` dengan 554/925 di-redaksi.
4. **Sertifikasi quote**: jalankan engine mode venue itu dengan
   `min_gap_points` menutup entry; gate = `quote flow` bertambah dan S20
   `summary_feed.csv` mencatat sampel pasangan provider.
5. **Sertifikasi order + Trades Discovery**: satu siklus entry→close pada
   akun demo dengan jurnal order ber-hash + `summary_trades.csv` 13 kolom
   terisi; parity Orders-vs-journal 1:1 seperti prosedur 2026-12-02.
6. **Promosi label**: pindahkan baris registry connector dari `template` ke
   `native` hanya setelah tahap 1-5 lulus. Hasil tiap tahap dicatat pada satu
   file bukti per venue: salin `docs/venue-cert/TEMPLATE.md` menjadi
   `docs/venue-cert/<venue>.md` dan isi gate exit-code, akun demo, tanggal,
   serta residual risk. Tanpa file itu, promosi label belum lengkap.

FIX TLS + log sesi (S24): `cfix_quote_ssl`, `cfix_trade_ssl`, `hftfeed_ssl`,
`orderfix_ssl` membungkus sesi FIX terkait dengan implicit TLS pada port
yang sama (verifikasi CA dari `third_party/ca-bundle.crt`, override env
`HFT_CA_BUNDLE`). Versi protokol diatur `cfix_quote_tls`, `cfix_trade_tls`,
`hftfeed_tls`, `orderfix_tls`; backend mbedTLS 3 yang di-vendor hanya mendukung
TLS 1.2 sehingga nilai selain `TLS12` = fatal exit `2` (bukan fallback diam-diam
ke TCP polos). `fix_log_enabled` + `fix_log_dir` (default `state/fixlog`)
menulis per sesi `<session>-<host>.messages.current.log` dan
`.event.current.log` (append, rotasi di luar engine) dengan tag 554/925 selalu
di-redaksi. `--check-config` mencetak baris `fix tls: ...` tanpa secret.

Jadwal entry (S20/S22, default off; jam kerja wall-clock di zona jadwal): `schedule_enabled` (true/false atau
1/0), `schedule_start_utc` / `schedule_end_utc` (`HH:MM`; start inklusif, end
eksklusif), `schedule_days` (`Mon..Sun`, `1..7`, CSV, rentang `1-5`/`Mon-Fri`,
`*`, kosong = Senin-Jumat), `schedule_news_blackouts`
(`START/END;START/END`, ISO UTC `YYYY-MM-DDTHH:MM:SSZ`, maks 16),
`schedule_timezone` (`UTC` default, `America/New_York`, `Europe/London`;
DST otomatis) dan `schedule_holidays` (`YYYY-MM-DD` sekali atau `MM-DD`
setiap tahun, CSV, maks 64). Jam kerja dan tanggal holiday memakai wall-clock
zona itu; news blackout tetap timestamp UTC absolut dan menang atas state
lain. Hari holiday menghasilkan state `HOLIDAY` dan memblokir entry
sepanjang hari lokal. `start == end` berarti sepanjang hari pada hari yang
diizinkan; window overnight milik hari start (Jumat 22:00-02:00 mencakup
Sabtu 00:00-02:00). Jadwal hanya menggate **entry baru** — exit, TP/SL dan
watchdog tidak pernah digate.

Profil bernama: `schedule_profiles: "asia,london"` (maks 8 termasuk `global`)
lalu `schedule.<id>.enabled`, `.start_utc`, `.end_utc`, `.days`, `.timezone`,
`.holidays`, `.news_blackouts`, `.close_all`. Tab link lewat field `scheduler`
di preset: `global` (default) atau id profil. Link yang tidak dikenal dibuang
saat startup dan memblokir entry, bukan membukanya. Dengan
`schedule_close_all: true` (global) atau `schedule.<id>.close_all: true`,
engine menutup semua posisi yang ter-link sekali saat masuk
`CLOSED`/`NEWS BLACKOUT`/`HOLIDAY` (WP7 Scheduler **Close All**).
`schedule_enabled`/profil dengan nilai tidak valid = fatal exit `2`.
`--check-config` mencetak window, zona, holiday, state efektif, dan
`close_all=on|off` per profil.

UI **Workspace -> Schedule** menampilkan state/next-change per profil dan
bisa mengubah window, zona, holiday, atau link prosesor secara live. Perubahan
itu hanya di memori proses melalui mapping additif `hft_ui_schedule_edit_v1`
(tidak menulis config repo; hanya preset yang sudah ada dan autosave aktif
yang bisa ikut tersimpan). Mapping diagnostik lama tetap ada: engine lama
tanpa `hft_ui_schedule_v2` tampil `SCHEDULE MAPPING OFF` dan UI tidak pernah
mengasumsikan entry terbuka.

---

## 4. Rahasia & profil koneksi

Kebijakan repo: **tidak ada secret di file config**.

| Sumber | Dipakai untuk |
|---|---|
| Env `CFIXAPI_PASSWORD` | password FIX cTrader/cFIX |
| Env `HFTFEED_PASSWORD` | hftfeed (trial ditunda) |
| Env `CTRADER_CLIENT_SECRET` / `CTRADER_ACCESS_TOKEN` | cTrader OpenAPI |
| Env `EA_AUTH_TOKEN` | token bridge EA (harus sama dengan `InpAuthToken` di EA) |
| Env `METRICS_TOKEN` | bearer `/metrics` & dashboard |
| Env `HFT_ANCHOR_PRIVATE_KEY` | path PEM privat penandatangan anchor (bukan isi key; di luar repo) |
| UI **Connections** → profil bernama | MT5, MT4 dan cTrade/cFIX; password DPAPI di `%LOCALAPPDATA%\hft-platform\profiles\{mt5,mt4,ctrade}\<nama>.json` (di luar repo) |
| UI **Strategy Trading** → START TRADING | menjalankan `hft_mvp.exe` dengan nama profil; password tidak pernah masuk argv |
| UI **Strategy Trading** → STOP TRADING | hold 0,8 dtk: blokir entry baru lalu command shutdown graceful; tidak pernah flatten |
| UI **Connections** → **Catalogue (S1)** | routing metadata dari `servers.dat`/INI atau input manual di `%LOCALAPPDATA%\hft-platform\connection_catalogue.txt` (di luar repo; tanpa login/password/token/latency) |
| UI **Connections** → panel **Connector registry** (per sub-tab) | info read-only: venue/id/protocol/maturity; template editor offline tetap ada di kode tetapi bukan tab tersendiri; tanpa file, socket, login, latency atau secret value |

Engine membaca store DPAPI **hanya bila file benar-benar ada** (default built-in
tidak pernah menimpa config repo). Password store tidak pernah ditulis ke repo.

Prosedur profil bernama (UI saja):

1. Tab **Connections** -> **MT5** -> tombol `+`. Isi Profile name, Feeder
   port, Executor port, Login/Password/Server (login terminal, hanya
   referensi). **Save**.
2. Tab **cTrade** -> tombol `+`. Isi Profile name, Host name, Port,
   Password, SenderCompID, TargetCompID, SenderSubID. **Save**.
   Username (553) tetap dari `cfix_username` di config engine.
3. Opsional: tab **MT4** -> tombol `+` untuk profil MT4 (default feeder
   `20004`, executor `21004`). Profil MT4 dapat dipilih sebagai executor A/B
   pada START; attach/quote/fill/PROTECT/STOP, partial close, pending expiry
   dan PROTECT accept/reject sudah demo-accepted.
4. Tab **Strategy Trading** -> sub-tab **OneLeg** (cTrade + satu EA) atau
   **TwoLeg** (dua EA A/B). Pilih profil pada dropdown executor gabungan
   (`MT5 / <nama>` atau `MT4 / <nama>`), isi **Strategy symbol** dari daftar
   `symbols` config (atau ketik manual), lalu **Venue symbol** per leg bila
   nama di terminal broker berbeda. Baris cTrade menampilkan `cFIX id <n>`
   read-only dari `cfix_symbol`.
5. **START TRADING**. UI menjalankan `hft_mvp.exe` (hidden, proses
   terpisah) dengan `--symbol=<kanonik>`, `--mt5-profile-a`/`--mt4-profile-a`,
   dan (TwoLeg) `--mt5-profile-b`/`--mt4-profile-b`; `--wire-a`/`--wire-b`
   selalu dikirim (field kosong = kanonik), sehingga `symbol_map` config tidak
   menimpa simbol yang terlihat di panel. Password tidak pernah ditulis ke
   argv; engine mendekripsi DPAPI saat start. **STOP TRADING** (hold 0,8 dtk)
   memblokir entry baru lalu meminta shutdown graceful tanpa flatten.


UI boleh dibuka sebelum engine. Setelah engine hidup, reader UI mencoba
attach tiap 500 ms; tidak perlu menutup UI. Profil FIX 4.4 sengaja
**ditunda** (form read-only, Save/Delete nonaktif).

Argumen engine ekuivalen (tanpa UI):

```bat
hft_mvp.exe --config=..\..\config\cfix_multiasset_live.json --symbol=XAUUSDs ^
  --mt5-profile-a="TradeQuo A" --ctrade-profile="ICM cFIX"
```

`--mt5-profile=<nama>` adalah alias untuk profil A. `--mt4-profile-a=` /
`--mt4-profile-b=` memakai store MT4 dengan semantik port yang sama; memakai
keduanya untuk leg yang sama dengan varian MT5 adalah FATAL (exit 2).
`--symbol=<kanonik>` menyempitkan daftar `symbols` config secara indeks agar
`hftfeed_symbol_key` dan `cfix_symbol` tetap sejajar; simbol di luar config
= FATAL, dan pada mode cFIX indeks tanpa id juga FATAL. `--wire-a`/`--wire-b`
adalah nama simbol di terminal broker (1..11 karakter `[A-Za-z0-9._#-]`):
feed leg dipetakan `wire -> kanonik`, `AUDIT|`/`SPEC|`/`ORDER|` memakai nama
wire, dan jawaban AUDIT dinormalisasi kembali ke kanonik. START dari UI selalu
mengirim nilai efektif (field kosong = kanonik). Hanya engine-first (tanpa UI
dan tanpa `--wire-*`) yang memakai `provider.<venue>.symbol_map` (fallback
`symbol_map` global).
Profil bernama menimpa `connections.json` legacy dan nilai config. Untuk CLI,
env `CFIXAPI_PASSWORD` dipakai bila password profil kosong; **START TRADING**
memblokir profil cTrade tanpa password (UI tidak membaca env sebagai secret).
Port cTrade adalah quote session plain TCP, demo cFIX `5201`.

---

## 5. Menyiapkan MT5/MT4 (slow leg / eksekusi)

1. Login terminal secara manual (TradeQuo `TradeQuo-Demo`, IC Markets
   `ICMarketsSC-Demo`). Engine tidak menyimpan kredensial MT5.
2. Aktifkan **Algo Trading** (tombol toolbar) dan ceklis *Allow Algo Trading*
   pada properti EA.
3. Whitelist `127.0.0.1`: Tools → Options → Expert Advisors → tambahkan
   `127.0.0.1` (tanpa whitelist: error 4014).
4. Buka chart simbol yang **persis** sama dengan `"symbols"` di config
   (TradeQuo gold = `XAUUSDs`; suffix `s` sudah ditangani test/proc).
5. Attach `connectors/mt5/MqlPriceFeeder.mq5` (feeder, default port `20003`
   untuk broker A; `20004` untuk broker B) dan
   `connectors/mt5/MqlTradeExecutor.mq5` (executor, default `21003` /
   `21004`). Untuk **MT4**, sumber ada di `connectors/mt4/`
   (`MqlPriceFeeder.mq4`, `MqlTradeExecutor.mq4`): compile di MetaEditor 4
   dengan **Allow DLL imports** aktif, lalu attach. Simpan pasangan port-nya
   sebagai profil di **Connections -> MT4** (default `20004`/`21004`, boleh
   berbeda; jangan memakai port yang sama dengan MT5) dan pilih
   `MT4 / <nama>` di dropdown executor Strategy Trading. Jalur MT4
   attach/quote/fill/PROTECT/STOP, partial close, pending expiry dan
   PROTECT accept/reject sudah demo-accepted.
6. Jika engine memakai `EA_AUTH_TOKEN`, isi `InpAuthToken` di executor dengan
   value yang sama. Setelah connect, EA mengirim `AUTH|<token>` dan engine
   menolak dan mengabaikan report palsu sampai token benar.
7. Untuk broker-side TP/SL (S8), compile ulang `MqlTradeExecutor.mq5` (MT5)
   atau `MqlTradeExecutor.mq4` (MT4) di MetaEditor lalu attach versi baru:
   perintah `PROTECT|ticket|sl|tp` hanya dipahami EA yang memuat handler ini.
   EA yang memuat handler outcome menjawab `PROTECTED|ticket|sl|tp` atau
   `PROTECTFAIL|ticket|err|sl|tp`; engine mencatat
   `PROTECT ... FAILED err=... - broker rejected; engine TP/SL stays
   authoritative` dan tidak menganggap bracket yang ditolak sebagai aktif.
   EA lama akan mencatat `unknown line from engine` di Experts log dan tidak
   memasang bracket maupun menjawab outcome, jadi cek log EA setelah entry
   pertama sebelum mengandalkan bracket broker.
8. Satu feeder + satu executor per terminal; EA kedua pada port yang sama
   akan ditolak secara eksplisit (`SECOND EA rejected`).
9. MT4 memakai import `ws2_32.dll` (Allow DLL imports) dan hanya menerima
   fill policy `auto`; fok/ioc/return ditolak. Jangan memakai port yang sama
   untuk MT4 dan MT5. Attach/quote/fill/PROTECT/STOP, partial close, pending
   expiry dan PROTECT accept/reject sudah demo-accepted; tetap uji ulang di
   demo sebelum dipakai produksi.

---

## 6. Menjalankan live

Dua cara; **jangan** menjalankan dua engine pada namespace yang sama.

### A. Satu entry point: `hft_ui.exe` (disarankan)

```bat
cd /d C:\workspace\hft-platform\build_release\Release
hft_ui.exe
```

Jalankan UI dari PowerShell yang sama dengan env opsional `EA_AUTH_TOKEN`,
`METRICS_TOKEN`, `HFT_ANCHOR_PRIVATE_KEY`; child engine mewarisi environment itu.
Password cFIX tidak perlu env bila tersimpan di profil.

Di jendela UI:

1. **Connections -> MT5 -> `+`**. Isi Profile name, Feeder port,
   Executor port, Login/Password/Server (referensi terminal), lalu **Save**.
2. **Connections -> cTrade -> `+`**. Isi Profile name, Host name, Port,
   Password, SenderCompID, TargetCompID, SenderSubID, lalu **Save**.
3. Opsional **Connections -> Catalogue (S1)**. Tempel path `servers.dat` /
   INI export MT5, tekan **Analyze**, lalu filter/sort. **Use selected**
   mem-prefill form MT5/cTrade dan ditolak bila editor masih punya input
   belum disimpan. **Check** hanya readiness offline; Trades Discovery dan
   logon tetap deferred. **Ping** adalah TCP connect eksplisit tanpa payload.
4. Opsional. Di **Connections**, tiap sub-tab menampilkan panel **Connector
   registry** read-only (venue/id/protocol/maturity) untuk familinya
   (MT5/MT4/cTrade/FIX 4.4/Feed). Editor template routing offline (Validate
   route / Render template, FIX 4.4 / crypto API / ITCH / MT4/MT5 EA / cTrader
   Open API) tetap ada di kode tetapi tidak lagi menjadi tab tersendiri; kolom
   kredensial hanya menerima **nama env**; tidak membuka socket, tidak
   menyimpan file/profil, dan `READY` bukan sertifikasi venue. Sumber
   MQL4 native ada di `connectors/mt4/`; attach/quote/fill/PROTECT/STOP,
   partial close, pending expiry dan PROTECT accept/reject sudah demo-accepted.
5. **Strategy Trading**. Sub-tab **OneLeg** (cTrade + satu EA) atau
   **TwoLeg** (EA A + EA B), profil executor, **Strategy symbol** dan
   **Venue symbol** per leg, serta path config engine.
6. Tekan **START TRADING**.

UI menjalankan `hft_mvp.exe` sebagai child process hidden (bukan dirinya
sendiri), menulis stdout/stderr ke
`%LOCALAPPDATA%\hft-platform\engine_ui_last.log`, lalu attach ke bridge yang
sama. Tidak perlu menutup/restart UI. Argv hanya memuat path config absolut
dan **nama profil**; password tidak pernah masuk argv.

### B. Engine-first CLI (tanpa tombol Start)

```bat
cd /d C:\workspace\hft-platform\build_release\Release
set CFIXAPI_PASSWORD=****
set EA_AUTH_TOKEN=****            rem optional; same as InpAuthToken
set METRICS_TOKEN=****           rem optional
hft_mvp.exe --config=..\..\config\cfix_multiasset_live.json --check-config
hft_mvp.exe --config=..\..\config\cfix_multiasset_live.json > ..\..\logs\run.log 2>&1
```

Untuk profil bernama:

```bat
hft_mvp.exe --config=..\..\config\cfix_multiasset_live.json ^
  --mt5-profile-a="TradeQuo A" --ctrade-profile="ICM cFIX"
```

`--check-config` mencetak path config yang dipakai, CWD, mode, venue, port EA
(`20003`/`21003`), simbol, risk limit, dan baris profil (password hanya
`present`/`missing`). Ia keluar tanpa socket/thread. Exit `0` = config load,
exit `2` = path eksplisit hilang/kosong, profil/schedule invalid, atau file
`--strategy-override` tidak valid.

UI **Strategy Trading -> STRATEGY BASELINE** dapat menimpa sebagian parameter
strategi per simbol tanpa mengubah file config di repo. Dengan
`Apply baseline at START` aktif, UI menulis
`%LOCALAPPDATA%\hft-platform\strategy_override.ini` lalu menambahkan
`--strategy-override=<path absolut>` ke argv engine. Engine hanya menerima
allow-list (`min_gap_points`, `max_spread_points`, `lot`, `exit_mode`,
`combined_target_points`, `leg_tp_points`, `leg_sl_points`,
`pair_confirm_ms`, `pair_tp_money`, `pair_sl_money`, dan parameter hold
terkait), memvalidasi lot terhadap `max_position_per_symbol` efektif (global
atau `<SYM>.max_position_per_symbol` dari `risk_guard.ini`), lalu menaruh
nilai sebagai overlay di memori sebelum config dibaca. File repo, port, dan
password tidak disentuh. Nilai efektif juga terlihat di
`hft_mvp.exe ... --strategy-override=<path> --check-config`.

### C. Urutan proses

- Engine-first tetap sah: engine hidup, lalu `hft_ui.exe` attach.
- UI-first juga sah: UI hidup tanpa snapshot, lalu START TRADING (atau engine
  manual) memunculkan mapping. Reader UI retry tiap 500 ms.
- Satu UI controller per namespace; UI kedua = **OBSERVER** read-only.
- Tutup UI tidak mematikan engine. **STOP TRADING** di tab Strategy Trading
  (hold 0,8 dtk) memblokir entry baru lalu meminta shutdown graceful ke
  engine: preset/venue stats disimpan, feed di-join, jurnal di-flush, lalu
  proses keluar. STOP tidak
  pernah flatten; posisi tetap terbuka di broker dan exit berhenti bersama
  engine. Bila engine tidak keluar dalam 8 dtk dan ia adalah child UI,
  tersedia **FORCE TERMINATE (UI child)** (hold 0,8 dtk) yang melewati
  penyimpanan preset/venue stats. Engine-first tidak disentuh paksa oleh UI;
  hentikan dari terminal/supervisor.

Tanda hidup:
- log engine: `SYSTEM ready — cooldown Ns` lalu `SYSTEM entries ENABLED`;
- `ea executor … EA client connected` (executor) dan `tcp source … feeder connected`
  (feeder);
- `ea audit :21003 XAUUSDs|<count>|...` periodik = ground truth terminal;
- UI pill **ENGINE LIVE**, tab Dashboard tick bertambah.

Jika mulai dengan posisi terbuka (journal tidak kosong), engine menahan entry dan
mencetak `RECOVERY ...` sampai AUDIT terminal diterima — lihat §8.

---

## 7. Desktop UI (`hft_ui`) — UI-P0 + UI-P1/P2

| Tab | Isi |
|---|---|
| Dashboard | metric strip (ticks/orders/fills/latency/ready), **Datafeed Analyse** per leg (source, bid, ask, spread pt, last-tick age, TPS, FRESH/STALE/NEVER), buku posisi per simbol (lot bertanda, P&L berwarna), grafik latency 60 s (pause/resume, wheel zoom, reset) |
| Processors | tabel engine (nama, strategy, state, net, realized, signals, orders, fills/closes, gap) — klik baris untuk memilih; Datafeed Analyse engine terpilih; panel Protection (Execution Control + Slippage Control: SAFE / PAUSED-RESTART-REQUIRED, counter above/total, consecutive/limit, sisa spacing, open positions); tombol Pause/Resume entries, START/STOP processor, lalu grup **EMERGENCY CLOSE** terpisah: FLATTEN PAIR / FLATTEN engine / FLATTEN ALL dengan press-and-hold 0,8 dtk |
| Connections | profil bernama MT5, MT4 dan cTrade/cFIX: tombol `+`, **Save**, **Delete**, **Test ports** (listener IPv4 lokal; tidak membuka koneksi ke port EA) / **Test TCP** (TCP polos ke host quote, tanpa logon/kredensial), daftar profil di kanan; password di-mask, indikator stored/empty; banner **RESTART REQUIRED** bila profil disimpan/dihapus saat engine hidup (UI-child: stop lalu START lagi; engine-first: restart `hft_mvp` manual); FIX 4.4 read-only **postponed**; sub-tab **Catalogue (S1)** berisi panel **Find endpoints** (MT5/MT4 scan file; cTrader/FIX 4.4 dari registry; Feed: listener UDP lokal, scan direktori replay, DPDK hanya info) plus filter/sort/readiness/prefill; tiap sub-tab konektor menampilkan panel **Connector registry** read-only (katalog 41 halaman WP7 + adapter native, label native/template/catalogued; deferred disembunyikan; template routing offline tetap ada di kode, tanpa socket atau kredensial); sub-tab **Feed** read-only (listener/replay/DPDK info) |
| Strategy Trading | sub-tab **OneLeg** (cTrade quote + satu executor EA) dan **TwoLeg** (dua executor EA A/B; cTrade tidak dipakai); dropdown executor gabungan `MT5 / <nama>` atau `MT4 / <nama>`; **config symbol** read-only (blok ekonomi `engines`/venue/contract config) + **Symbol** per leg di kolom kanan account profile: dropdown dari Market Watch terminal (`LIST|SYMBOLS` EA: `XAUUSDs`, `AUDUSD.ecn`) atau id wire sesi cFIX (`TERMINAL (n)`); daftar config **tidak pernah** ditawarkan sebagai simbol venue (ejaan broker berbeda-beda); tanpa jawaban terminal dropdown menampilkan `TERMINAL LIST UNAVAILABLE` + field manual; jawaban terakhir di-cache `symbol_cache.txt` sebagai `LAST SEEN (n) - engine offline`; nama yang dipilih harus ada di daftar terminal (merah + START diblok bila tidak); picker tetap bisa dipakai saat engine hidup (hanya menyimpan pref START berikutnya); TwoLeg menolak dua profil dengan login/server sama meski namanya berbeda; **START TRADING** meluncurkan `hft_mvp.exe` proses terpisah; **STOP TRADING** hold 0,8 dtk = blokir entry baru lalu shutdown graceful tanpa flatten |
| Orders / Audit | audit trail engine, **newest first**: timestamp, engine, kind berwarna, teks stretch; filter engine/kind/substring; baris `REJECT` juga memuat `RISK <gate>: <alasan>` untuk risk manager, session/drawdown, execution/slippage guard, margin/notional, daily loss, twin/pair, stale feed, dan risk-manager (satu baris per engine+gate per 30 dtk); tooltip baris berisi timestamp/engine/kind/teks penuh dan hover menjeda daftar; **Hold updates**, **Copy latest 200**, **Export CSV** (`audit_export_<unix>.csv` di CWD UI), **Clear view** (UI saja); hitungan event drop bila UI tertinggal |
| Backtester | runner **isolated**: jalankan `hft_backtest.exe` sebagai proses terpisah (hidden), stdout/stderr ditangkap ke `%LOCALAPPDATA%\hft-platform\backtest_last.log`, tampil read-only di tab; ada PID/elapsed/exit code dan tombol STOP. Tidak pernah menjalankan `hft_mvp` kedua atau menyentuh bridge live |
| Workspace (UI-P1/P2) | rail per-processor (state, net, realized, open, signals) + **Overview** (KPI, FAST vs SLOW comparator, guard, 7 event terakhir), **Chart** (bid fast/slow + gap, 30/60/120 s, 10 Hz in-memory, Hold/Reset), **Orders** (250 event lifecycle dari audit ring), **Log** (300 event, filter + All engines), **Debug** (nilai bridge mentah), **Settings** (chart + identitas), **Schedule** (state gate entry UTC, window, hari, next change, news blackout — read-only). **Read-only**: START/STOP engine ada di Strategy Trading, pause dan flatten tetap hanya di Processors |
| Options | preset layout **Trade / Analyse / Debug**, default tab & Workspace view saat start, window chart, dan identitas engine read-only. Preferensi UI disimpan di `%LOCALAPPDATA%\hft-platform\ui_prefs.ini` (bukan repo; tanpa password) |

**Strategy Trading / START TRADING**: profil di `%LOCALAPPDATA%\hft-platform\profiles\` (di luar repo).
Engine membaca profil saat start; mengubah profil tidak mengubah engine yang sedang hidup. START
dikunci bila sudah ada snapshot live atau child engine aktif, jadi hentikan engine dulu untuk ganti
profil. Child engine memperoleh namespace `HFT_UI_BRIDGE` yang sama dan tetap hidup bila UI ditutup.

**Status bar** (bawah, satu baris): CPU/MEM/DISK, env/mode, engine terpilih, uptime, PID, bridge age,
source + link (`ok`/`wait`/`down`) + last-tick age FAST dan SLOW, sisa order spacing (ms), signals,
orders, dan UTC. Warna/teks alert tetap di strip alert di atas konten, bukan hanya di status bar.

**Test koneksi** tidak membuktikan jalur trading: `Test ports` hanya melihat listener loopback (belum
tentu EA profile itu yang attach — bukti ada di AUDIT/POS), dan `Test TCP` hanya connect TCP polos
(tanpa TLS, logon FIX, atau kirim password). Jalankan test broker sesungguhnya saat market buka.

**Workspace** tidak pernah mengirim order. Chart menyimpan sampel 10 Hz di memori UI
(2048 per engine, sekitar 205 s) dan hilang saat UI ditutup; Orders/Log dibaca dari
audit ring 512 event, jadi bukan arsip tiket broker. Semua kontrol destruktif tetap di
tab **Processors** dengan arm 5 dtk.

**Schedule** (S20) read-only: `CLOSED` dan `NEWS BLACKOUT` hanya memblokir entry
baru; exit, TP/SL, holding-time, reaper dan watchdog tetap jalan. Engine config
memakai UTC (`schedule_start_utc` inklusif, `schedule_end_utc` eksklusif,
`schedule_days` rentang/CSV, `schedule_news_blackouts` absolut). Bila mapping
diagnostik tidak ada, tab menampilkan `SCHEDULE MAPPING OFF` — tidak pernah
menganggap entry open. S17 Copier, S18 Remote, S19 Clicker dan S23 Alerts tidak
disertakan pada UI ini.

**Identitas**: title bar native & judul in-app menampilkan env (`DEMO`/`LIVE`/`REPLAY`/`CUSTOM`),
mode, host, akun cFIX, dan role (`[OBSERVER]`). `LIVE` merah (uang riil), bukan indikasi sehat.
Hover `hft-platform` = build UI + build engine + mode/host/account. Engine tanpa metadata
ditampilkan **META OFF** — UI tidak mengarang angka nol untuk feed/guard.

**Tombol**:
- **START TRADING / STOP TRADING** = siklus proses engine, hanya di tab
  Strategy Trading. START meluncurkan child `hft_mvp.exe`; STOP (hold 0,8 dtk)
  memblokir entry baru segera lalu meminta shutdown graceful. STOP **bukan**
  flatten dan **bukan** pengganti STOP processor: exit/TP/SL berhenti bersama
  proses, posisi tetap di broker.
- **STOP/START processor** = entry engine terpilih saja; exit tetap dikelola engine.
- **Pause/Resume entries** = gate entry **global**; exit tetap jalan, child TWAP/VWAP dibatalkan.
- **FLATTEN PAIR** (engine twoleg) = tutup **kedua kaki** simbol yang sama — engine memperluas target
  ke sibling leg; jangan pernah menutup satu kaki hedge.
- **FLATTEN <engine>** = tutup tiket engine itu; **FLATTEN ALL** = semua tiket semua engine.
- Kontrol flatten dipisah dari Pause/Resume dan START/STOP oleh garis + judul `EMERGENCY CLOSE`;
  klik cepat tidak pernah meng-arm.
- Hold-to-confirm: tahan tombol arm 0,8 dtk, lalu tahan `CONFIRM ...` 0,8 dtk. Arm kedaluwarsa 5 dtk,
  **Esc**/pindah tab membatalkan, dan konfirmasi dalam <0,5 dtk dari arm diabaikan. Bar progress
  muncul di dasar tombol. `Flatten tab` di Workspace v3 memakai hold 0,8 dtk yang sama.
  Pada engine **META OFF** flatten per-engine dinonaktifkan (hanya FLATTEN ALL).
- Command dengan target basi = no-op + audit `FLATTEN ignored`; **tidak** melebar jadi flatten-all.

**Satu pengendali**: hanya satu `hft_ui` per namespace yang boleh mengirim command. Instance kedua
masuk **OBSERVER** read-only (badge di title + alert strip, tombol & editor Connections nonaktif).
Tutup instance pertama untuk mengambil alih.

**Namespace uji/backtest**: set `HFT_UI_BRIDGE=<nama>` di **kedua** proses (engine dan UI) supaya
mapping snapshot/meta dan mutex kontrol memakai suffix `_<nama>`. Default kosong = bridge produksi.
UI boleh start **sebelum atau sesudah** engine. Reader mencoba attach tiap 500 ms; UI-first
menampilkan STALE/META OFF sampai mapping muncul, lalu menjadi ENGINE LIVE/LIVE tanpa restart.
Engine tanpa meta v1 tetap kompatibel — hanya panel datafeed/guard yang diganti penjelasan.

---

## 8. Recovery, watchdog, dan reconcile

File state (gitignored):
- `state/positions.journal` — tiket yang dibuka/ditutup engine (sumber kebenaran buku);
- `state/orders.journal` — siklus hidup order S/R;
- `state/compliance/orders.csv` — audit trail hash-chain SHA-256 (lihat §9);
- `state/ticks.key` — kunci AES-256 arus tick bila `persist_encrypt: true`.

Log yang perlu dikenal:

| Log | Arti | Tindakan |
|---|---|---|
| `WATCHDOG probe order=… SYM` | REPORT telat; engine minta AUDIT dan membatalkan order resting | tunggu 1–2 baris berikutnya |
| `WATCHDOG no-fill order=…` | tidak ada fill dilaporkan; gate engine dilepas, tiket terminal yang muncul tetap ditutup lewat rekonsiliasi | cek `ea audit` apakah count berubah |
| `REVERT orphan pair …` | satu kaki hedge terisi, kembarannya reject/void → kaki terisi ditutup | cek jurnal kedua broker |
| `RECOVERY journal=N …` | restart dengan tiket terbuka; entry ditahan | biarkan engine jalan |
| `RECOVERY adopt …` | tiket ada di journal dan terminal; buku dibangun ulang pada harga open | exit TP/SL tetap aktif |
| `RECOVERY close-unknown …` | tiket hanya ada di terminal (REPORT hilang = orphan) — engine mengirim close | cek `ea audit` turun |
| `RECOVERY drop-stale …` | tiket hanya ada di journal (sudah ditutup manual) — journal dibersihkan | tidak ada aksi |
| `RECOVERY … entries stay gated` | engine tidak menemukan venue/simbol untuk snapshot; entry ditahan | cek port/simbol EA; engine minta AUDIT lagi otomatis |
| `EMERGENCY book matches broker SYM (N tickets)` | AUDIT periodik (S7) cocok dengan buku engine | tidak ada aksi |
| `EMERGENCY missing/volume/side/unknown …` | AUDIT periodik berbeda dari buku engine; alasan ditulis per tiket | engine langsung menutup tiket broker + entry pause `emergency_resume_sec` |
| `EMERGENCY close …` / `journal close …` / `book reset …` | flatten darurat dijalankan: tiket ditutup, journal ditutup, buku lokal di-reset | cek `ea audit` = 0 dan kedua jurnal sebelum entry lagi |
| `EMERGENCY discard stale audit` | snapshot AUDIT datang setelah REPORT baru atau lewat 2× interval; tidak dipakai | tidak ada aksi |
| `SMART close …` | slippage entry menyerap ambang edge; posisi/pair langsung ditutup (S10) | tidak ada aksi; cek kualitas fill bila sering |
| `VOLUME … equity=… -> …` | sizing S12 (risk%/divider) menghitung lot dari equity, dibatasi Min/Max dan LotStep | tidak ada aksi; throttle 5 s |
| `OPEN sent … (split)` | NTrades memecah satu sinyal menjadi beberapa child pada grid lot yang sama | jumlah child = ntrades (atau lebih kecil bila volume kurang) |
| `PROTECT … sl=… tp=…` | bracket SL/TP broker terpasang pada tiket single-leg (S8) | cek log EA `PROTECT <ticket> ... ret=` |
| `PROTECT … unsupported/failed` | venue bukan EA atau EA belum terhubung; exit internal tetap aktif | pastikan `order_venue: "ea"` dan EA CONNECTED |
| `PROTECT … trail sl=…` | SL broker digeser ke breakeven/trailing | tidak ada aksi; throttle `protect_throttle_ms` |
| `ALGO cancelled … entries gated` | STOP/Pause/Flatten membatalkan slice TWAP/VWAP yang belum terkirim | tidak ada aksi |
| `CLOCK offset-ms=… limit=…` | jam host vs exchange melewati `max_clock_offset_ms` | sinkronkan waktu host (NTP) |

**Fallback manual**: bila ragu, di KEDUA terminal gunakan *Close All* untuk simbol
yang diperdagangkan; pastikan `ea audit` menunjukkan count 0. Saat flat, hentikan
engine lalu arsipkan `state/positions.journal`; jangan pernah menghapus journal saat posisi terbuka.

Batas yang diketahui: untuk posisi hasil-adopt, state pair TwoLeg (gap terkunci)
tidak dipulihkan; TP/SL per-leg tetap aktif. Fan-out multi-account hanya memulihkan
buku akun primary.

---

## 9. Compliance & export (MiFID-style)

Setiap order dan report dicatat ke `state/compliance/orders.csv` (CSV, kolom
`ts_ns,…,prev_hash,hash`). Setiap baris ber-hash SHA-256 atas prev_hash + isi baris,
jadi penyuntingan/penyisipan terdeteksi saat verifikasi.

```bat
hft_compliance --verify state\compliance\orders.csv
hft_compliance config\cfix_multiasset_live.json state\compliance\orders.csv
```

- `--verify` → `CHAIN OK (N events)` atau lokasi pelanggaran.
- Mode kedua menulis `state/reports/rts_transactions.csv` (RTS 6/23-style: waktu
  UTC, venue, instrument, sisi, qty, harga, kondisi, buyer/seller, strategi) dan
  `state/reports/best_execution.csv` (order, fill, reject, avg slippage points,
  avg latency ms per venue).
- Buyer/seller diambil dari env `MIFID_BUYER_ID` / `MIFID_SELLER_ID`; default
  `UNKNOWN` (isi LEI di deployment nyata).
- Retensi: `compliance_retention_days` menghapus file lama di direktori compliance.
- Setiap start engine menulis baris `kind=3 SESSION_START` sehingga id order yang
  berulang antar-restart dapat dipisahkan.
- Batas: hash-chain ini tamper-*evident*; submission XML ARM ke venue/ARM tetap
  di luar repo.

### Anchor bertanda tangan (R-06)

Rewriter lokal bisa menghitung ulang seluruh CSV dari GENESIS. Anchor append-only
menyimpan checkpoint yang *ditandatangani* ECDSA P-256 (mbedTLS vendored) di file
terpisah, sehingga rewrite penuh tetap terdeteksi saat verifikasi silang.

```bat
hft_compliance --anchor-keygen state\compliance\anchor.key state\compliance\anchor.pub
hft_compliance --verify-anchor state\compliance\anchor.log state\compliance\orders.csv
hft_compliance --anchor-head state\compliance\anchor.log
```

Config engine (path publik boleh di repo; **private key hanya env**):

| Key | Arti |
|---|---|
| `compliance_anchor_path` | ledger checkpoint, mis. `state/compliance/anchor.log` |
| `compliance_anchor_public_key` | PEM publik untuk verifikasi |
| `compliance_anchor_every` | tulis checkpoint tiap N event (default 100) |
| Env `HFT_ANCHOR_PRIVATE_KEY` | path PEM privat; bila diset tiap checkpoint ditandatangani |
| Env `HFT_ANCHOR_PUBLIC_KEY` | override path publik untuk `--verify-anchor` |

- Format baris: `A|1|<events>|<chain_hash>|<ts_ns>|<prev_record_hash>|<sig_hex|->`
  dengan `prev_record_hash` = SHA-256 baris checkpoint sebelumnya (`GENESIS_A` awal).
- `verify` fail-closed: ledger hilang/korup, urutan hash putus, tanda tangan salah,
  atau CSV lebih pendek dari checkpoint terakhir → gagal.
- `--verify-anchor` memeriksa **seluruh** rantai CSV lalu mencocokkan setiap
  checkpoint; `--anchor-head` mencetak checkpoint terakhir untuk diekspor ke
  media WORM/off-host (objektif: salinan lokal tidak bisa memalsukan anchor yang
  sudah diekspor).
- Anchor menulis check point tiap `every` event; ekor < `every` tidak tercakup
  sampai checkpoint berikutnya. Private key tidak pernah ditulis ke config repo.

---

## 10. Backtester & generator

```bat
rem buat tick sintetis TFW1 (2 venue, venue B lagging)
python tools\make_ticks.py --out ticks\synth_xau.tfx --symbol XAUUSDs ^
  --minutes 5 --rate 4 --lag-sec 0.6 --vol-per-sqrt-sec 0.6 --seed 11

rem replay
hft_backtest.exe config\cfix_multiasset_live.json ticks\synth_xau.tfx
```

Output: ringkasan konsol (trades, pairs, win rate, gross/fees/net, max DD,
Sharpe per-trade, avg points), `state/reports/backtest_trades.csv` berisi
**satu baris per leg round-trip** (entry/exit ns, symbol, side, lots, entry/exit
Px, points, pnl, fees, net, venue, engine, leg, reason), dan
`state/reports/backtest_summary.json` berisi agregat, per-symbol, daftar
`sources`, serta `open_positions`/`pending_entries`.

**Input trace**: selain `.tfx` (TFW1), backtester menerima trace per-provider
`.ticks` (header HFTTICK1, output S20 `trace_enabled`) atau direktori
non-recursive berisi `*.tfx` + `*.ticks` (urutan nama). Bila ada `.ticks`, semua
record di-merge dan di-stable-sort berdasarkan `receive_ns` host — jam recv yang
sama untuk tiap provider. Input TFX murni tetap di-append sesuai urutan argumen
(semantik sesi). Ekor record < 64 byte diabaikan dan ditandai
`truncated_tail`; arsip TFWE terenkripsi ditolak (dekripsi/export dulu dengan
`hft_read_tfx`).

**Mode pair** mengikuti `<SYM>.engines`:

- `twoleg,twoleg` + `engine_venues` 2 venue: exit `combined_gap` (leg arm
  `leg_tp_points`/`leg_sl_points`, lalu target `combined_target_points`),
  `at_mean` (`exit_dev_points`), atau `tpsl`; `pair_confirm_ms`,
  `pair_tp_money`/`pair_sl_money` ikut disimulasikan. Kedua leg dikirim bersamaan
  dan pair baru hidup setelah keduanya fill.
- `hidden,hidden` + venue fast/primary/hedge: hold sampai
  `hidden_release_ms` sejak fill kedua, tutup hedge, lalu primary jalan tpsl.
- `multileg_venues` >= 3 venue + satu engine `twoleg` per venue
  (`multileg_multipliers`, `multileg_confirm_ms`): entry beli venue termurah +
  jual venue termahal, exit S14 yang sama.

Hanya satu pair live per symbol (semantik engine), dan pair butuh
`max_open_positions >= 2` di `risk_guard.ini`.

**Dari UI**: tab **Backtester** → isi `Config` dan `Tick files` (satu atau
beberapa `.tfx`, `.ticks`, atau direktori dipisahkan `;`) → **RUN ISOLATED
BACKTEST**. UI menjalankan `hft_backtest.exe` sebagai proses terpisah (bukan
`hft_mvp`), menangkap stdout/stderr ke
`%LOCALAPPDATA%\hft-platform\backtest_last.log`, dan menampilkan ringkasannya
read-only. Working directory proses anak adalah
`%LOCALAPPDATA%\hft-platform\backtest`, jadi report UI mendarat di
`...\backtest\state\reports\`; CLI tetap memakai CWD shell. **STOP**
menghentikan hanya proses anak itu; menutup UI juga menghentikannya.

**SCAN TRACE DIR** membaca `Trace dir` (default `state/trace`) dan
mencentang file `.ticks`/`.tfx` yang ikut dirun. **EXECUTION MODEL OVERRIDE**
mengirim `--open-ms`, `--close-ms`, `--max-slip`, `--zero-slip-pct`; nilai
berlaku untuk semua venue, sementara slippage/fee/seed config tetap. Report
JSON merekam nilai efektif. **RESULTS** menampilkan aggregate KPI dan tab
**Orders** / **Equity** / **Gap** dari `state\reports`, dengan EXPORT CSV.
**SET AS BASELINE** menyalin summary ke
`%LOCALAPPDATA%\hft-platform\backtest_baseline.json`; **Compare** menampilkan
current vs baseline dan `EXPORT COMPARE CSV`. Tidak ada file yang ditulis ke
repo.

Model eksekusi: entry diisi pada tick venue leg pertama setelah
`backtest_latency_ms` (default 150 ms) di sisi BBO + `backtest_slippage_points`
(default 2); exit memakai mark BBO venue → bid−slip (buy) / ask+slip (sell).
Komisi `backtest_fee_per_lot` per sisi. Model ini bisa dioverride per venue
(S21) lewat `backtest.venue<ID>.<kunci>`: `latency_ms` (open dan close
sekaligus), `open_latency_ms`, `close_latency_ms`, `slippage_points`,
`max_slippage_points`, `zero_slip_pct`, `fee_per_lot`, `commission_per_lot`.
Venue tanpa override mewarisi nilai global; override hanya mengganti kunci
yang disebut, `max_slippage_points` mengikuti slip hasil override bila
tidak diisi, dan venue di luar daftar memakai `for_venue()` fallback. Draw slip
memakai xorshift deterministik dari `backtest_seed`, jadi dua replay identik
menghasilkan hash report yang sama. Exit dijadwalkan per leg menurut
`close_latency_ms` venue-nya dan baru diisi saat tick venue tersebut tiba
(leg yang belum due ditahan). `backtest_summary.json` memuat `providers[]`
berisi model efektif tiap venue. Bila leg kedua belum fill dalam
`backtest_orphan_timeout_ms` (default 5000, 0 = off), leg yang sudah terbuka
di-revert dengan reason `orphan`. Batas: satu-leg hanya momentum/meanrev
(`ml_alpha` dan family lain ditolak); tidak ada S12 SPEC/volume-grid,
fill-mode/partial/reject, depth impact, S7 emergency reconciler, gate S20,
atau replay jurnal; posisi terbuka di akhir tidak di-mark dan dilaporkan WARN;
max DD per exit-group (dua leg pair = satu langkah) sedangkan Sharpe per leg;
TFWE terenkripsi tidak dibaca.

---

## 11. Benchmark

```bat
hft_bench.exe 200000
```

Angka acuan (mesin demo, Release): parse_px ±24 ns, parse_lots ±33 ns,
FixCodec ±3 µs/frame, momentum 40 ns, risk 230 ns, EA command 510 ns,
TickBuffer 22 ns. KPI roadmap: ingest < 500 ns, sinyal < 1 µs, risk < 500 ns,
order-encode < 1 µs — semuanya lulus untuk komponen CPU.

---

## 12. Supervisor

```powershell
powershell -ExecutionPolicy Bypass -File tools\run_supervisor.ps1 `
  -Config config\cfix_multiasset_live.json -Engine build_release\Release\hft_mvp.exe `
  -Ui build_release\Release\hft_ui.exe
```

Supervisor me-restart engine setelah crash (backoff 5 s, maksimum 20 kali),
merotasi `logs\engine.log` jika > 64 MB, dan me-restart bila `heartbeat_path`
tidak update lebih dari 10 s. Setelan dapat diubah lewat parameter.

---

## 13. Chaos audit & fuzzing

```bat
python tools\chaos_test.py --engine build_release\Release\hft_mvp.exe ^
  --config config\chaos_replay.json
```

Skenario: fake EA menerima order lalu **membuang REPORT pertama**; harness
meng-assert `SYSTEM entries ENABLED`, `WATCHDOG probe`, dan `WATCHDOG no-fill`.
Dipakai juga di CI (`chaos-ea` job).

Fuzz: `-DHFT_ENABLE_FUZZ=ON` dengan Clang membangun `hft_fuzz_fix`
(`fuzz/fuzz_fix.cpp`) yang menguji frame FIX, parser quotes, dan parser EA
dengan corpus `fuzz/corpus/`.

---

## 14. Troubleshooting

| Gejala | Sebab / Solusi |
|---|---|
| `ENGINE STALE` di UI | engine belum hidup atau sudah mati. Reader retry tiap 500 ms; tidak perlu restart UI. Cek proses/log engine, lalu START TRADING atau jalankan engine manual. |
| `META OFF` di UI | engine mempublish bridge v2 tetapi mapping `hft_ui_meta_v1` tidak tersedia; v2 tetap jalan. Relaunch `hft_mvp` dari build ini (UI tidak perlu restart bila engine hidup lagi dengan nama mapping sama) |
| EA log `err 4014` | `127.0.0.1` belum di whitelist terminal |
| EA `5272` | tidak ada listener di `20003`/`21003`. Cek log engine untuk `FATAL config` atau `config: … missing or empty — using defaults` (path `--config` salah untuk CWD ini), jalankan `--check-config`, lalu `netstat -ano \| findstr ":20003 :21003"`; pastikan hanya satu engine yang berjalan |
| `EA AUTH FAILED - disconnecting` | `InpAuthToken` EA ≠ env `EA_AUTH_TOKEN` engine |
| `unauthenticated traffic dropped` | EA tidak mengisi `InpAuthToken`; isi lalu re-attach |
| `STALE venue data` | salah satu feeder belum tick dalam `stale_limit_sec`; cek EA feeder & simbol chart |
| `route MISS symbol=…` | nama simbol chart ≠ entri `"symbols"`; gunakan nama persis broker (mis. `XAUUSDs`) |
| `SKIP max_open_positions` | stack penuh; tunggu exit atau FLATTEN ALL |
| `REJECT min order spacing` | `risk_guard.ini`
 min_order_spacing_sec (alias kompatibilitas min_order_time_sec;
 atau per-simbol) |
| `/metrics` 401 | `METRICS_TOKEN` diset; kirim `Authorization: Bearer <token>` dengan nilai persis |
| `RECOVERY … stay gated` | snapshot datang dari venue/simbol yang tidak punya engine; perbaiki port/simbol; engine akan mencoba AUDIT lagi |
| order limit tidak terisi | `entry_order_type` non-market memakai `limit_price`; watchdog membatalkannya di ~5 s bila belum ada REPORT |

---

## 15. Scope & keamanan

- Secret hanya lewat env atau DPAPI named profiles/Connections store (di luar repo).
  Argv engine memuat nama profil, bukan password; password MT5 hanya referensi terminal.
- EA listener loopback `127.0.0.1` + token; metrics loopback + bearer.
- Tick archive dapat dienkripsi saat diam (`persist_encrypt`, TFWE v2
  AES-256-CTR+HMAC, kunci DPAPI). Pembaca TFWE belum disertakan di tools;
  gunakan kunci `state/ticks.key` dan `open_tick_record` bila menulis tool arsip.
- Audit-chain: `compliance_anchor_path/year` opsional menulis checkpoint ECDSA
  P-256; verifikasi silang dengan `hft_compliance --verify-anchor`. Ekspor
  anchor ke media WORM/off-host dan XML ARM tetap prosedur deployment.
- Jaringan broker, MT5 VPS, dan hardware timestamping bersifat operasional
  (di luar repo).
