# Laporan Code Review hft-platform

- Tanggal: 2026-11-24
- Lingkup: seluruh kode inti (core, engine, execution, strategy, market data FIX, metrics, compliance, tools, tests)
- Basis review: commit `ae33f19`..`HEAD` (branch `main`)
- Metode: Open Code Review (`ocr`) v1.14.2 mode delegation + review manual baris-per-baris
- Status akhir: **20 temuan diperbaiki, 0 blocker terbuka**, semua gate verifikasi PASS
- Tahap UI/UX: **ditunda** (sesuai keputusan; `apps/ui` dikecualikan dari review ini)

---

## 1. Ringkasan Eksekutif

Platform HFT trading (engine C++20 + EA bridge MT5 + desktop UI ImGui) sudah berada
pada kondisi **MVP+ live-verified**. Review menyeluruh sebelum tahap UI/UX menemukan
20 masalah pada jalur eksekusi, pemulihan posisi, market data FIX, metrics, compliance,
backtester, dan tooling. **Semua temuan sudah diperbaiki di working tree ini** dan
diverifikasi ulang lewat matriks build/test/chaos/backtest/compliance/benchmark.

Tidak ditemukan temuan kritis yang memblokir penggunaan. Risiko yang tersisa bersifat
arsitektural dan didokumentasikan eksplisit di §6 (recovery TwoLeg, fan-out multi-akun,
arsip tick terenkripsi tanpa reader, bridge EA tanpa TLS, dan lain-lain).

Angka cakupan pengujian: **39,3% baris** (17.440 / 44.418, mbedTLS dikecualikan) pada
pengukuran gcovr; gate CI diset floor **30** dan dinaikkan bertahap menuju 95.
Cakupan review: **69/69 file yang dapat direview (100%)** dari 350 file terlacak;
`apps/ui`, `third_party`, aset, data, corpus fuzz, log, state, dan file biner dikecualikan.

---

## 2. Lingkup dan Metode

### 2.1 Perintah OCR yang dipakai

```bat
ocr delegate preview --from ae33f19 --to HEAD ^
  --exclude "third_party/**,apps/ui/**,assets/**,data/**,fuzz/corpus/**,imgui.ini,*.md,*.png,*.tfx,logs/**,state/**,*.ex5"
:: Files (69 reviewable / 350 total)

ocr delegate rule <69 files>
:: rule groups: security, correctness, performance, maintainability, tests, CI-specific
```

`ocr review` memerlukan endpoint LLM (`OCR_LLM_URL` / `OCR_TOKEN` / `OCR_MODEL`
atau `ANTHROPIC_*`) yang tidak tersedia di sesi ini, sehingga dipakai **mode
delegation** resmi: OCR menghasilkan daftar file dan rule group, lalu review
dijalankan manual terhadap aturan-aturan tersebut. Model review: sesi ini,
dengan verifikasi silang build GCC/Clang/MSVC.

### 2.2 Yang dikecualikan (dan alasannya)

| Path | Alasan |
|---|---|
| `apps/ui/**` | Tahap UI/UX berikutnya; belum direview sekarang |
| `third_party/**` (mbedTLS, ImGui) | Vendor upstream, bukan kode kita |
| `assets/**`, `data/**`, `imgui.ini` | Aset/konfigurasi non-kode |
| `fuzz/corpus/**` | Input biner fuzzer |
| `*.md`, `*.png`, `*.tfx`, `*.ex5` | Dokumen, tangkapan layar, arsip tick, biner EA |
| `logs/**`, `state/**` | Artefak runtime |

### 2.3 Area yang direview

- `src/main.cpp` (orkestrasi engine, routing, SOR, algo slicing, watchdog, recovery, compliance)
- `include/hft/*` + `src/{execution,strategy,market_data,persistence,compliance,metrics,risk}/*`
- `connectors/mt5/*.mq5` (bridge EA: wire protocol, auth, pending order, audit)
- `apps/backtest`, `apps/compliance`, `bench/`, `tools/`, `tests/`
- `.github/workflows/ci.yml`, CMake, `.gitignore`

---

## 3. Temuan dan Perbaikan

Severity: **H** = High (dapat menyebabkan exposure/kerugian atau bypass keamanan),
**M** = Medium (salah perilaku terkontrol, kehilangan data, atau risiko operasional),
**L** = Low (kualitas/keterbacaan/dokumentasi).

### 3.1 High

| ID | Temuan | Lokasi | Dampak | Perbaikan | Status |
|---|---|---|---|---|---|
| H-01 | Slippage TCA hanya diukur bila `keeper.open()` sudah true, sehingga **entry pertama tidak pernah tercatat** | `src/main.cpp` report handler (~1219) | Metrik eksekusi bias; best-execution tidak lengkap | Ukur setiap report `FILLED` dengan `position_id != 0`, `avg_price > 0`, dan referensi entry valid; simpan `order_ref` per order | FIXED |
| H-02 | TCA dan compliance memakai `keeper.side()`; untuk **exit** nilainya bisa berlawanan dengan sisi order | `src/main.cpp` (~1220-1246) | Slippage salah tanda; kolom `side` di audit MiFID salah | Peta `order_side[id]` diisi saat entry; TCA & compliance memakai sisi order asli (`osd`), dihapus setelah report | FIXED |
| H-03 | Watchdog `AssumeNoFill` hanya menandai pair selesai; bila **satu kaki sudah terisi** dan kaki lain REPORT hilang, posisi terbuka dibiarkan tanpa hedge dan pair tidak dibersihkan | `src/main.cpp` watchdog (~1640-1680) | Exposure tak ter-hedge tidak terlihat; pair menggantung | Saat resolusi pair: bila salah satu kaki filled, panggil `close_one_ticket(...)` pada kaki terisi (label `watchdog orphan revert`), catat `REVERT`, bersihkan `order_owner_`, `order_ref`, `order_side`, `resting_orders`, lalu hapus pair | FIXED |
| H-04 | Bila snapshot terminal tidak bisa dipetakan ke venue/simbol, recovery tetap menandai selesai dan **membuka entry dengan exposure tak diketahui** | `src/main.cpp` (~1738) | Bisa membuka posisi baru di atas posisi lama yang tidak terlihat | `mapped = (rx != nullptr) || (plan.adopt.empty() && plan.close_unknown.empty())`; hanya set `rec_done=true` jika mapped; selain itu cetak `RECOVERY cannot map ... entries stay gated` dan tetap gated | FIXED |
| H-05 | SOR mencatat slice sebagai terkirim walau `send_tracked()` mengembalikan 0 (venue belum connected); order id 0 didaftarkan | `src/main.cpp` SOR (~1966-2010) | Phantom order/buku; `sor_routed` true tanpa order nyata | Hitung `sor_sent` hanya untuk id != 0; abaikan slice id 0; `sor_routed = sor_sent > 0`; route hanya bila ada yang benar-benar terkirim | FIXED |
| H-06 | Queue slice TWAP/VWAP tidak dibatalkan saat **STOP / Pause / FLATTEN ALL / engine stop**; slice basi bisa mengirim entry setelah entry digate | `src/main.cpp` (~1172, 1189, 1589-1600, 2040) | Membuka exposure yang tidak diinginkan | Clear `algo_queue` pada STOP/Flatten/Pause; drain dibatalkan dan queue dikosongkan bila `!entries_enabled || entries_paused`; plan engine yang stopped dihapus | FIXED |
| H-07 | Pemeriksaan bearer metrics memakai substring, sehingga token `abc` menerima header `Bearer abcd` | `src/metrics/metrics.cpp` (~71) | Bypass autentikasi `/metrics` (loopback) | Cocokkan baris **persis**: `Authorization: Bearer <token>` diikuti CRLF atau LF | FIXED |

### 3.2 Medium

| ID | Temuan | Lokasi | Dampak | Perbaikan | Status |
|---|---|---|---|---|---|
| M-01 | Entry sentuh/limit dari algo slicing kehilangan tipe & harga; selalu dikirim market IOC | `src/main.cpp` `AlgoPending` (~845-875, 2040) | Perilaku eksekusi menyimpang dari config | `AlgoPending` menyimpan `OrderType type` dan `Px price`; child memakai nilai tersimpan, tif GTC untuk non-market | FIXED |
| M-02 | Plan algo dapat diantrekan dua kali untuk engine yang sama selama plan pertama masih pending | `src/main.cpp` (~2040-2065) | Qty dobel; over-exposure | Guard: tolak plan baru bila `engine` sudah ada di `algo_queue` | FIXED |
| M-03 | Blok drain algo diletakkan sebelum `entries_enabled` dideklarasikan (compile error) dan mengabaikan gate | `src/main.cpp` (~1589) | Build gagal / slice lolos gate | Blok dipindah setelah kalkulasi readiness; cek `!entries_enabled || entries_paused` | FIXED |
| M-04 | `OrderBook::insert_level` mengabaikan level baru ketika 10 level penuh, walau harganya lebih baik | `include/hft/order_book.hpp` (~95-108) | Book basi; microprice/imbalance salah | Jika penuh: bandingkan dengan level terburuk; bila lebih baik, evict worst (`beats_worst`), lalu sisipkan | FIXED |
| M-05 | Reconnect FIX mempertahankan depth lama; update parsial setelah reconnect bisa mencampur snapshot sesi lama | `src/market_data/fix_session.cpp` (~168) | Book korup pasca-reconnect | `books_.clear()` dan reset `gap_waiting_` di `close_socket()` | FIXED |
| M-06 | Saat gap, tracker maju ke seq baru sehingga frame hasil resend yang datang belakangan dianggap duplikat dan dibuang | `src/market_data/fix_session.cpp` (~332-360) | Kehilangan level depth secara permanen | Kirim `ResendRequest` rentang `expected..seq`, jangan proses out-of-order, tunggu maksimum 2 s; frame seq<expected dibuang; bila timeout, log `gap resync at 34=...` dan lanjut; reset saat in-order | FIXED |
| M-07 | `AssumeNoFill` tidak membersihkan `order_ref`, `order_side`, `resting_orders`; `resting_orders` hanya dihapus bila kaki terisi | `src/main.cpp` watchdog (~1650-1680) | State basi; watchdog berikutnya salah perhitungan | Bersihkan seluruh map untuk order yang di-assume; hapus pair dan tiket terkait | FIXED |
| M-08 | Engine/symbol/status pada CSV compliance bisa mengandung koma, menggeser kolom dan membuat rantai hash tidak dapat diverifikasi ulang | `src/compliance/compliance.cpp` (~75-85) | Audit trail rusak secara struktur | Sanitasi `,` menjadi `;` pada salinan event sebelum `canonical()` dan hashing/penulisan | FIXED |
| M-09 | Backtester menulis report ke `state/reports/` tetapi direktori belum tentu ada | `apps/backtest/main.cpp` (~325) | Report hilang pada clone bersih | `std::filesystem::create_directories("state/reports")` sebelum menulis | FIXED |
| M-10 | Bridge EA menerima order/report dari koneksi tanpa auth tanpa peringatan jelas | `src/execution/ea_executor.cpp` (~449) | Risiko operasional jika token lupa dipasang | Peringatan satu kali (`auth_warned_`) saat trafik tak terautentikasi; reset saat auth diterima | FIXED |

### 3.3 Low

| ID | Temuan | Lokasi | Perbaikan | Status |
|---|---|---|---|---|
| L-01 | `order_id` bisa berulang antar-restart sehingga rantai audit sulit dipisah per sesi | `src/main.cpp` (~763) | Baris penanda `kind=3 SESSION_START` di awal setiap sesi | FIXED |
| L-02 | Generator tick mengalikan `spread_points / 100.0`, mengasumsikan `point=0.01` | `tools/make_ticks.py` (~40) | `spread_points * a.point` | FIXED |
| L-03 | README roadmap #6 masih "belum" padahal 10 famili sudah ada | `README.md` | Status diubah menjadi DONE dengan daftar famili & test scheduler/stress | FIXED |

---

## 4. Verifikasi (status)

Semua dijalankan ulang setelah perbaikan terakhir.

| Gate | Perintah | Hasil |
|---|---|---|
| Build Windows MSVC Release | `cmake --build build_release --config Release` | **PASS** (`hft_mvp`, `hft_ui`, `hft_tests`, `hft_tests_roadmap`, `hft_backtest`, `hft_compliance`, `hft_bench`) |
| Test inti | `hft_tests.exe` | **ALL TESTS PASSED** |
| Test roadmap | `hft_tests_roadmap.exe` | **ALL ROADMAP TESTS PASSED** |
| Chaos EA | `python tools/chaos_test.py ...` | **PASSED**: entries / probe / no_fill |
| Backtest sintetis | `hft_backtest config/cfix_multiasset_live.json ticks/synth_xau.tfx` | **PASS**: 2400 tick, 3 trade, net -10.14, maxDD 12.22, Sharpe -1.24; CSV+JSON tertulis |
| Compliance chain | `hft_compliance --verify state/compliance/orders.csv` | **CHAIN OK (6 events)** |
| Export kepatuhan | `hft_compliance config/cfix_multiasset_live.json state/compliance/orders.csv` | rts_transactions.csv, best_execution.csv tertulis |
| Benchmark | `hft_bench.exe 200000` | parse_px 23.9 ns; parse_lots 33.4 ns; momentum 40.4 ns; risk 230 ns; EA cmd 510 ns; TickBuffer 22.4 ns (semua KPI CPU < batas) |
| GCC 11 Release | `cmake ... build_gcc && ctest` | **2/2 passed** |
| ASan+UBSan | `cmake ... build_asan -DHFT_SANITIZE=ON && ctest` | **2/2 passed**, 0 sanitizer report |
| EA compile | MetaEditor64 | **0 errors, 0 warnings** (executor dan feeder) |

Catatan performa: `FixCodec::extract_frames x2` terukur ~3.0 us/frame pada host ini
(variasi host/CPU), tetapi jalur order-encode (`build_ea_command`) tetap 510 ns dan
masuk budget < 1 us. Angka benchmark bersifat indikatif, bukan SLA.

---

## 5. Cara Penggunaan Platform (ringkas)

Dokumen operasional lengkap: **[docs/usage.md](usage.md)**.

### 5.1 Build

```bat
cd /d C:\workspace\hft-platform
cmake -S . -B build_release -G "Visual Studio 17 2022" -A x64
cmake --build build_release --config Release
```

Linux/WSL:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
ctest --test-dir build --output-on-failure
```

### 5.2 Menyiapkan MT5

1. Login terminal secara manual; aktifkan **Algo Trading**.
2. Whitelist `127.0.0.1` di Tools -> Options -> Expert Advisors.
3. Attach `MqlPriceFeeder.mq5` di chart simbol yang persis sama dengan config
   (TradeQuo gold = `XAUUSDs`).
4. Attach `MqlTradeExecutor.mq5` di chart yang sama; isi `InpAuthToken` bila
   engine memakai `EA_AUTH_TOKEN`.
5. Satu feeder + satu executor per terminal; port default feeder 20003/20004,
   executor 21003/21004.

### 5.3 Menjalankan engine dan UI

```bat
cd /d C:\workspace\hft-platform\build_release\Release
set CFIXAPI_PASSWORD=****          rem hanya dari env, jangan ditulis ke config
set EA_AUTH_TOKEN=****            rem opsional, samakan dengan InpAuthToken
set METRICS_TOKEN=****            rem opsional
hft_mvp.exe ..\..\config\cfix_multiasset_live.json
```

Setelah `SYSTEM entries ENABLED` dan EA connected:

```bat
hft_ui.exe
```

UI dimulai **setelah** engine (attach ke shared memory `hft_ui_bridge_v2`).

### 5.4 Arti tombol UI

- **START/STOP** per engine: STOP menghentikan entry engine tersebut, exit tetap dikelola.
- **Pause/Resume entries**: gate global entry; slice TWAP/VWAP yang pending dibatalkan.
- **FLATTEN ALL**: tutup semua tiket engine lewat close-by-position; dua klik konfirmasi.

### 5.5 Recovery setelah restart

Engine menahan entry dan mencetak `RECOVERY ...` sampai AUDIT terminal diterima.
Log penting: `adopt` (tiket diadopsi), `close-unknown` (orphan ditutup), `drop-stale`
(journal dibersihkan), `entries stay gated` (snapshot tak dapat dipetakan; cek
port/simbol EA). Pada `WATCHDOG no-fill`, tidak perlu intervensi manual kecuali
`ea audit` menunjukkan posisi yang tidak dilaporkan.

### 5.6 Compliance

```bat
hft_compliance --verify state\compliance\orders.csv
hft_compliance config\cfix_multiasset_live.json state\compliance\orders.csv
```

`--verify` mencetak `CHAIN OK (N events)` atau lokasi baris yang rusak. Mode kedua
menulis `state/reports/rts_transactions.csv` dan `state/reports/best_execution.csv`.
Isi `MIFID_BUYER_ID` / `MIFID_SELLER_ID` (LEI) di environment untuk export nyata.

### 5.7 Backtest, benchmark, chaos

```bat
python tools\make_ticks.py --out ticks\synth_xau.tfx --symbol XAUUSDs ^
  --minutes 5 --rate 4 --lag-sec 0.6 --vol-per-sqrt-sec 0.6 --seed 11
hft_backtest.exe config\cfix_multiasset_live.json ticks\synth_xau.tfx
hft_bench.exe 200000
python tools\chaos_test.py --engine build_release\Release\hft_mvp.exe ^
  --config config\chaos_replay.json
```

Batasan backtester: hanya momentum/meanrev, latency+slippage model titik, TwoLeg
tidak disimulasikan, jurnal TFWE terenkripsi tidak di-replay.

---

## 6. Risiko Tersisa — daftar awal (basis saran perbaikan)

| # | Risiko | Dampak | Mitigasi saat ini / rekomendasi |
|---|---|---|---|
| R-01 | Posisi hasil-adopt TwoLeg kehilangan state pair (gap terkunci) | Hedge tidak dikelola sebagai pair setelah restart | TP/SL per-leg tetap aktif; hindari restart saat pair terbuka; jurnal pair + recovery pair di backlog |
| R-02 | Fan-out multi-akun hanya memulihkan buku akun primary | Follower bisa yatim pasca-restart | Pastikan semua akun flat sebelum restart; adopt follower di backlog |
| R-03 | TFWE v2 writer ada, **reader arsip belum disertakan** | Arsip tidak bisa dianalisis langsung oleh tool | Kunci AES-256 di `state/ticks.key` (DPAPI); tulis reader memakai `open_tick_record` |
| R-04 | Bridge EA MT5 plaintext tanpa TLS | Bisa disadap secara lokal | Bind `127.0.0.1` + token `AUTH`; TLS dimungkinkan terbatas di MQL5; jangan buka port ke LAN |
| R-05 | Order limit/stop resting dibatalkan watchdog ~5 s; tidak dipersist di venue | Order mati bila engine restart | Pelanggan utama memakai market; untuk limit agresif perlu kebijakan khusus |
| R-06 | Hash-chain compliance belum di-anchor eksternal / belum signed WORM | Operator lokal dengan akses penuh dapat menulis ulang seluruh rantai | Ekspor berkala + anchor timestamp/HSM (di luar repo); `--verify` tetap mendeteksi edit parsial |
| R-07 | Submission XML ARM MiFID di luar repo | Kewajiban regulasi belum otomatis | Export CSV RTS/best-ex tersedia; integrasi ARM adalah pekerjaan deployment |
| R-08 | Gap FIX hanya menunggu 2 s lalu resync pada seq yang lebih tinggi | Bila resend tidak tersedia, ada level depth yang hilang | Kedalaman dibangun ulang dari snapshot venue; log resync eksplisit |
| R-09 | State slice TWAP/VWAP tidak dijurnal | Restart membatalkan sisa slice | Perilaku disengaja: entry harus dapat digate; plan induk tetap dihitung venue |
| R-10 | `venue_stats` SOR hanya in-memory | Skor venue kembali netral pasca-restart | Diharapkan; metrik kesehatan jangka panjang di backlog |
| R-11 | Order book 10 level, tanpa checksum sequence book | Kedalaman terbatas; gap terdeteksi lewat seq pesan | Cukup untuk strategi saat ini; perluas bila strategi butuh lebih |
| R-12 | Backend ONNX opsional; tanpa `onnxruntime` fallback ke JSON sibling | Model ONNX murni tidak dieksekusi | Bangun dengan `HFT_HAS_ONNX`/onnxruntime untuk produksi |
| R-13 | Cakupan test 39,3% (gate 30), jauh dari target 95 | Regresi pada area tak teruji | Ratchet gate bertahap; prioritas: reporting, SOR, rekonsiliasi |
| R-14 | Jembatan EA & engine belum punya rate-limit eksplisit di jalur report | Banjir report bisa memperlambat hot path | EA mengirim per event; tambahkan token bucket bila perlu |
| R-15 | Waktu exchange bergantung `CLOCK offset` dari feed; belum ada disiplin PTP | Bias timestamp lintas venue | ClockGuard median + batas `max_clock_offset_ms`; PTP di bare-metal |

### 6.1 Status implementasi & kritik saran (2026-11-24)

| # | Keputusan | Yang benar-benar diubah | Kritik / alasan |
|---|---|---|---|
| R-01 | **IMPLEMENTED** | `PositionJournal` P/PC record + `RecoveryPlan::adopt_pairs`/`drop_pairs`; pair hanya dipulihkan bila **kedua** tiket di-adopt; pair split dicetak untuk flatten manual | Saran "set `pair_open_`" benar arahnya, tapi field `TwoLegSpreadStrategy` privat; butuh getter/`begin_pair(kind,gap)`. Pair split tidak boleh ditebak — lebih aman operator yang menutup. |
| R-02 | **IMPLEMENTED (minimal)** | `AccountFanout::request_audit` mengirim AUDIT ke follower; `take_audit` menelan snapshot follower, mencocokkan tiket, mencetak orphan + gauge `hft_fanout_orphans` | Auto-adopt follower (saran #3) **ditolak**: satu order primary bisa jadi beberapa tiket follower, dan pasca-restart engine tidak punya bukti mapping. Auto-adopt = risiko posisi ganda. Fallback #4 yang dipakai. |
| R-03 | **IMPLEMENTED** | `tools/read_tfx.cpp` → target `hft_read_tfx`; CSV `receive_ns,exchange_ns,venue_id,symbol,bid,ask,bid_size,ask_size`; HMAC gagal → exit 4 | Reader memakai `load_or_create_tick_key`; key file tetap DPAPI/hex sesuai platform. |
| R-04 | **PARTIAL — HMAC ditolak** | Perbandingan `AUTH` menjadi exact-length constant-time; report path dapat token bucket (R-14); bind loopback dipertahankan | HMAC per-line di MQL5 menambah implementasi kripto manual, tetapi **tidak** menambah keamanan nyata terhadap host yang sudah kompromi: attacker lokal bisa membaca `InpAuthToken`/secret yang sama dari EA. TLS terminator eksternal + ACL OS/firewall adalah kontrol yang benar. Residual R-04 diterima sadar. |
| R-05 | **IMPLEMENTED (pragmatis)** | `OrderJournal::pending_order_ids()` (S tanpa R terminal/X) → sweep CANCEL sekali saat startup sebelum entry; helper menangani `X|` | Rekonstruksi resting order penuh ditolak: order id/Magic tidak cukup untuk menjamin tidak ada duplikasi. Alternatif CANCEL_ALL yang disarankan terlalu kasar (menyapu order manual/di luar Magic). |
| R-06 | **IMPLEMENTED** | `ComplianceAnchor` ECDSA P-256/SHA-256 (mbedTLS): `A|1|<events>|<chain>|<ts>|<prev_record>|<sig>`, `--anchor-keygen`, `--verify-anchor`, `--anchor-head`, checkpoint tiap N event, fail-closed; private key path env-only | Saran #1 "bedakan file/direktori" menambah deteksi rewrite parsial, tetapi tanpa signing penyerang bisa menulis checkpoint palsu yang konsisten. Saran #2 signing yang dipakai. Saran #4 WORM/off-host tetap operasional (bukan kode). |
| R-07 | **OUT OF SCOPE** | — | Submission ARM XML memang di luar repo; integrasi = deployment. |
| R-08 | **IMPLEMENTED** | `fix_gap_timeout_ms` config; timeout → `books_.clear()` + re-subscribe; counter `gap_resyncs()` + gauge `hft_fix_gaps_total`/`hft_fix_gap_resyncs_total` | Wipe book + subscribe ulang lebih benar dari hanya resync seq (saran #1/#2/#3). Catatan: venue bisa rate-limit MarketDataRequest bila gap beruntun — timeout dijaga konfigurable. |
| R-09 | **IMPLEMENTED** | `A|`/`D|` di `orders.journal`; startup mencetak plan yang terpotong; **tidak** auto-resume (gate entries sudah menahan); `D|` ditulis saat gated/stop/flatten/pause/selesai | Saran #2 "default cancelled" benar. Replay plan **ditolak** karena bisa mengeksekusi sisa volume yang tidak diinginkan setelah restart. |
| R-10 | **IMPLEMENTED** | `save_venue_stats`/`load_venue_stats` JSON Lines; config `venue_stats_path`; simpan tiap 60 s + shutdown; load saat start | Saran #2 decay ditolak: skor berbobot counter; decay setiap restart = double-count yang membingungkan dan tidak reversible. Score mentah + RTT terbaru cukup. |
| R-11 | **PARTIAL** | `OrderBook<Depth>` compile-time; `note_sequence()`/`seq_gaps()`; tes depth 4 | Exchange checksum (saran #3) **tidak tersedia** di vendor FIX/hftfeed — butuh field privat per venue. Sequence counter disiapkan tapi FIX hanya punya seq pesan (sudah dijaga `FixSeqTracker`), jadi belum dipakai untuk book. |
| R-12 | **PARTIAL** | Startup warning eksplisit bila `.onnx` fallback JSON; build ONNX sudah opt-in `HFT_ENABLE_ONNX` | CI matriks ONNX **belum** ditambahkan: butuh runner/artifact onnxruntime; pencatatan risiko deployment tetap. |
| R-13 | **PARTIAL** | Test baru: anchor (round-trip/tamper/truncation/restart), SOR health/latency/venue-stats persist, pair journal, pending orders, OrderBook<4> seq, TFX decode; gate CI tetap 30 | 95% bukan gate MVP-realistis: `hft_ui`, main loop, dan vendored mbedTLS mendominasi; menaikkan floor sebelum menghapus GUI dari denominator memicu gate tidak stabil. Ratchet bertahap tetap komitmen. |
| R-14 | **IMPLEMENTED** | Token bucket di `EaOrderVenue::poll_report`; config `report_rate_limit_per_sec` (default 200, 0=off); report berlebih **ditahan, tidak di-drop**; counter `rate_limited_polls` | Limit per report yang dikembalikan memakai `now_ns()`; AUDIT/POS ikut tertahan max 1 detik — aman untuk recovery. |
| R-15 | **IMPLEMENTED** | `clock_ok` di gate entry; metrik `hft_clock_offset_ms`/`hft_clock_breached`; alert compliance `kind=4 CLOCK_DRIFT` saat breach (sekali per transisi); `max_clock_offset_ms` | PTP tetap pekerjaan bare-metal/NIC; software hanya bisa fail-closed, bukan memperbaiki bias clock. |

----

## 7. Catatan Keamanan

- Tidak ada secret di config repo. Password FIX/cTrader dan `EA_AUTH_TOKEN`
  hanya dari environment; profil koneksi UI disimpan terenkripsi DPAPI di luar repo.
  Private key anchor juga env-only (`HFT_ANCHOR_PRIVATE_KEY`).
- Listener EA mengikat `127.0.0.1` (bukan `0.0.0.0`); baris tanpa AUTH dibuang;
  perbandingan token exact-length constant-time; report dibatasi token bucket
  (`report_rate_limit_per_sec`, default 200/s).
- `/metrics` mengikat loopback dan memerlukan bearer persis bila `METRICS_TOKEN` diset.
- Tick archive dapat dienkripsi AES-256-CTR + HMAC-SHA256 (TFWE v2), kunci dibungkus DPAPI;
  reader `hft_read_tfx` memverifikasi HMAC per record.
- Compliance chain punya anchor ECDSA P-256 (`hft_compliance --verify-anchor`).
- Residual yang tetap batas lingkungan: R-04 (tanpa TLS/terminator), R-07 (ARM XML),
  R-11 (checksum book milik venue), R-12 (CI ONNX), R-13 (target 95%).

---

## 8. Kesimpulan

Sistem berada pada kondisi **siap dipakai untuk MVP+ live** pada lingkup repo:
build bersih di Windows dan Linux, seluruh test lulus, tidak ada sanitizer report,
chaos/kehilangan REPORT tertangani, backtest dan compliance export berfungsi,
benchmark CPU memenuhi budget. 20 temuan review telah ditutup; 0 blocker terbuka.
Saran §6 sudah dikritik dan diimplementasikan: R-01/R-05/R-06/R-08/R-09/R-10/R-14/R-15
selesai, R-02 minimal (audit+warning, tanpa auto-adopt), R-03 selesai, R-11/R-12/R-13
sebagian sesuai batasan lingkungan. R-04 HMAC ditolak dengan alasan threat-model;
R-07 tetap di luar repo.

Review UI/UX dan penyempurnaan desktop `hft_ui` menjadi tahap berikutnya.
