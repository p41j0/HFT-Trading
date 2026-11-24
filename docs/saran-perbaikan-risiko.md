# Saran Perbaikan Risiko Tersisa (§6) — In-Repo

> [!NOTE]
> Disusun berdasarkan analisis kode sumber aktual. Risiko R-07 (ARM XML MiFID) dikecualikan karena di luar repo. Setiap saran menyertakan file terdampak, pendekatan teknis, dan estimasi kompleksitas.

---

## Prioritas 1 — Risiko Exposure Finansial

### R-01: Recovery TwoLeg kehilangan state pair

**Masalah**: `PositionJournal` hanya mencatat `O|` (open) dan `C|` (close) per tiket individual — tidak ada konsep "pair" (dua kaki yang saling terkait). Setelah restart, engine tidak tahu bahwa tiket X di venue A dan tiket Y di venue B adalah satu hedging pair.

**File terdampak**:
- [recovery.hpp](file:///c:/workspace/hft-platform/include/hft/recovery.hpp)
- [recovery.cpp](file:///c:/workspace/hft-platform/src/execution/recovery.cpp)
- [main.cpp](file:///c:/workspace/hft-platform/src/main.cpp) (area recovery ~L1700–L1748, area hedge_pairs)

**Saran perbaikan**:

1. **Tambah record jenis baru `P|` (Pair) di `PositionJournal`**:
   ```
   P|<pair_id>|<ticket_a>|<venue_a>|<ticket_b>|<venue_b>|<entry_gap>|<pair_kind>|<ts_ns>
   ```
   Tambah field `pair_kind` (0 = buy A/sell B, 1 = buy B/sell A) dan `entry_gap` agar `TwoLegSpreadStrategy::pair_entry_gap_` bisa dipulihkan.

2. **Perluas `RecoveryPlan`** dengan field `adopt_pairs`:
   ```cpp
   struct RecoveredPair {
       uint64_t ticket_a, ticket_b;
       uint32_t venue_a, venue_b;
       Px       entry_gap;
       int      pair_kind;
   };
   // Tambah di RecoveryPlan:
   std::vector<RecoveredPair> adopt_pairs;
   ```

3. **Pada recovery di `main.cpp`**: setelah adopt individu, baca `adopt_pairs` → set `pair_open_ = true`, `pair_kind_`, `pair_entry_gap_` di `TwoLegSpreadStrategy`, dan rebuild `hedge_pairs` di main loop.

4. **Jurnal pair saat entry fill**: di handler REPORT area ~L1219 ketika pair terbentuk (kedua kaki filled), panggil `journal.append_pair(...)`.

**Kompleksitas**: Medium-High (~2-3 hari). Perlu menambah format jurnal + recovery logic + test.

---

### R-02: Fan-out multi-akun hanya memulihkan primary

**Masalah**: `AccountFanout::take_audit()` ([account_fanout.hpp#L159–L161](file:///c:/workspace/hft-platform/include/hft/account_fanout.hpp#L159-L161)) hanya meneruskan audit dari primary — follower **tidak pernah di-audit**.

**File terdampak**:
- [account_fanout.hpp](file:///c:/workspace/hft-platform/include/hft/account_fanout.hpp)

**Saran perbaikan**:

1. **Perluas `request_audit` dan `take_audit`** agar juga mengirim AUDIT ke setiap follower venue:
   ```cpp
   void request_audit(const char* symbol) override {
       primary_->request_audit(symbol);
       for (auto& f : followers_)
           f.venue->request_audit(symbol);
   }
   ```

2. **Di `take_audit`**, kumpulkan snapshot dari primary + semua follower. Kembalikan `TerminalSnapshot` gabungan, atau pisahkan menjadi `primary_snapshot` + `follower_snapshots[]` agar reconciler bisa memetakan tiket follower.

3. **Tambah `PositionJournal` per follower** (atau satu jurnal gabungan dengan kolom `account_id`), agar `build_recovery_plan` bisa dijalankan per akun.

4. **Fallback minimal**: jika full audit terlalu kompleks, setidaknya kirim AUDIT ke follower dan **log peringatan** jika follower punya posisi yang tidak cocok — agar operator bisa menutup manual.

**Kompleksitas**: Medium (~2 hari). Perlu refactor `IOrderVenue::request_audit` interface.

---

### R-05: Order limit/stop resting tidak di-persist

**Masalah**: Order resting (limit/stop GTC) hanya dilacak di `resting_orders` map in-memory ([main.cpp ~L1649–L1668](file:///c:/workspace/hft-platform/src/main.cpp#L1649-L1668)). Setelah restart, order yang masih hidup di venue menjadi orphan tak terlacak.

**File terdampak**:
- [recovery.hpp](file:///c:/workspace/hft-platform/include/hft/recovery.hpp) — `OrderJournal`
- [main.cpp](file:///c:/workspace/hft-platform/src/main.cpp)

**Saran perbaikan**:

1. **`OrderJournal` sudah ada** — extend format `S|` record untuk menyertakan `OrderType` dan `TimeInForce`, serta tambah record `X|` (cancel confirmed):
   ```
   S|<id>|<symbol>|B|<lots>|<price>|<venue>|<type>|<tif>|<ts_ns>
   X|<id>|<ts_ns>
   ```

2. **Pada startup**: load `OrderJournal`, hitung order yang dikirim (`S|`) tapi belum punya `R|FILLED`, `R|REJECTED`, atau `X|`. Ini adalah kandidat resting.

3. **Kirim `CANCEL` ke venue** untuk setiap kandidat resting yang ditemukan, atau tambahkan mereka ke `reaper` agar watchdog menangani.

4. **Alternatif pragmatis** (lebih sederhana): pada startup, kirim AUDIT + "CANCEL_ALL" command ke EA untuk membersihkan semua pending order. Ini lebih aman dan menghindari kompleksitas order-matching pasca-restart.

**Kompleksitas**: Low-Medium (~1-2 hari).

---

## Prioritas 2 — Integritas & Keamanan

### R-06: Hash-chain compliance tanpa anchor eksternal

**Masalah**: `ComplianceLog::verify()` ([compliance.cpp#L100–L145](file:///c:/workspace/hft-platform/src/compliance/compliance.cpp#L100-L145)) mem-verify chain secara lokal — tapi operator dengan akses file bisa **rewrite seluruh chain** dari GENESIS tanpa terdeteksi.

**File terdampak**:
- [compliance.hpp](file:///c:/workspace/hft-platform/include/hft/compliance.hpp)
- [compliance.cpp](file:///c:/workspace/hft-platform/src/compliance/compliance.cpp)

**Saran perbaikan**:

1. **Periodic anchor ke file terpisah (append-only, beda direktori/volume)**:
   ```cpp
   // Setiap N event (mis. 100), tulis checkpoint:
   // <anchor_file>: <event_count>|<latest_hash>|<timestamp>
   void ComplianceLog::checkpoint_anchor(const std::string& anchor_path);
   ```
   Anchor file di lokasi berbeda (atau read-only share) membuat rewrite parsial terdeteksi.

2. **Signed hash**: gunakan asymmetric signing (mbedTLS sudah ada di vendor). Generate keypair saat setup; private key disimpan DPAPI-wrapped terpisah dari chain. Setiap checkpoint di-sign:
   ```cpp
   struct AnchorRecord {
       uint64_t    event_count;
       std::string chain_hash;
       std::string signature;   // RSA/ECDSA sign(chain_hash)
       Nanos       ts_ns;
   };
   ```

3. **Tambah `--verify-anchor` mode** di `hft_compliance` yang mem-crosscheck anchor records vs chain.

4. **Rekomendasi tambahan** (di luar kode tapi in-repo sebagai docs): prosedur operasional untuk mengekspor anchor ke media WORM (write-once) secara berkala.

**Kompleksitas**: Medium (~2 hari untuk anchor file; 3-4 hari dengan signing).

---

### R-04: Bridge EA plaintext (tanpa TLS)

**Masalah**: Komunikasi EA ↔ Engine ([ea_executor.cpp](file:///c:/workspace/hft-platform/src/execution/ea_executor.cpp)) plain TCP pada loopback. Jika mesin dikompromikan atau port dibuka ke LAN, order bisa disadap/diinject.

**File terdampak**:
- [ea_executor.hpp](file:///c:/workspace/hft-platform/include/hft/ea_executor.hpp)
- [ea_executor.cpp](file:///c:/workspace/hft-platform/src/execution/ea_executor.cpp)
- [MqlTradeExecutor.mq5](file:///c:/workspace/hft-platform/connectors/mt5/MqlTradeExecutor.mq5)

**Saran perbaikan** (pragmatis, dalam batasan MQL5):

1. **HMAC per-line** — MQL5 tidak support TLS, tapi bisa komputasi HMAC-SHA256 (MQL5 punya `CryptEncode`). Skema:
   ```
   ORDER|<id>|BUY|EURUSD|0.01|0|<nonce>|<hmac(shared_secret, nonce+payload)>
   ```
   - Engine memverifikasi HMAC sebelum memproses.
   - EA memverifikasi HMAC pada REPORT.
   - Mencegah injection tanpa shared secret.

2. **Nonce / sequence counter**: tambahkan monotonic counter per-session untuk mencegah replay attack. Reject jika counter mundur.

3. **Hardening bind**: tambahkan validasi peer address di `accept_client()` — hanya terima koneksi dari `127.0.0.1` yang sudah dijamin oleh bind, tapi log warning keras jika sesuatu tidak terduga terjadi.

4. **Dokumentasi**: tambahkan catatan di [usage.md](file:///c:/workspace/hft-platform/docs/usage.md) bahwa port EA **WAJIB** tidak di-expose ke jaringan (firewall rule).

**Kompleksitas**: Medium (~2-3 hari, sebagian besar di sisi MQL5).

---

## Prioritas 3 — Stabilitas Operasional

### R-14: Rate-limit jalur report EA

**Masalah**: `poll_report()` ([ea_executor.cpp#L383–L490](file:///c:/workspace/hft-platform/src/execution/ea_executor.cpp#L383-L490)) membatasi parsing ke `kMaxReportsPerPoll = 64`, tapi tidak ada rate-limit waktu per detik. Burst 64 report per poll-cycle masih bisa membanjiri hot path.

**Saran perbaikan**:

1. **Token bucket di `poll_report()`**:
   ```cpp
   // Di EaOrderVenue:
   static constexpr int kReportBudgetPerSec = 200;
   int    report_budget_ = kReportBudgetPerSec;
   Nanos  budget_reset_ns_ = 0;
   
   // Di awal poll_report():
   if (now_ns() - budget_reset_ns_ >= 1'000'000'000LL) {
       report_budget_ = kReportBudgetPerSec;
       budget_reset_ns_ = now_ns();
   }
   if (report_budget_ <= 0) return std::nullopt; // throttle
   --report_budget_;
   ```

2. **Log warning** saat budget habis agar operator tahu ada anomali.

3. **Config-driven**: tambahkan `"report_rate_limit"` di config JSON agar bisa disesuaikan per-deployment.

**Kompleksitas**: Low (~0.5 hari).

---

### R-08: Gap FIX hanya menunggu 2s lalu resync

**Masalah**: Di [fix_session.cpp#L340–L361](file:///c:/workspace/hft-platform/src/market_data/fix_session.cpp#L340-L361), gap handling kirim `ResendRequest` lalu tunggu 2s. Jika resend tidak datang, langsung jump — level depth hilang permanen.

**Saran perbaikan**:

1. **Request full snapshot ulang** setelah gap timeout. Tambahkan `request_snapshot()` yang mengirim `MarketDataRequest` (35=V) ulang dengan `263=0` (snapshot) untuk simbol yang terdampak:
   ```cpp
   if (gap_timeout) {
       books_.clear();  // wipe stale depth
       subscribe();     // re-subscribe → triggers fresh full snapshot
       gap_waiting_ = false;
   }
   ```

2. **Configurable gap timeout**: ganti hardcoded 2s menjadi `cfg_.gap_timeout_ms` (default 2000).

3. **Gap counter per-simbol** di metrics, agar operator bisa monitor kualitas feed:
   ```cpp
   gauge("hft_fix_gaps_total", gaps_);
   gauge("hft_fix_gap_resyncs_total", gap_resyncs_);
   ```

**Kompleksitas**: Low (~1 hari).

---

### R-09: State slice TWAP/VWAP tidak dijurnal

**Masalah**: `algo_queue` ([main.cpp ~L1588–L1640](file:///c:/workspace/hft-platform/src/main.cpp#L1588-L1640)) hilang saat restart. Ini **disengaja**, tapi bisa diperbaiki tanpa mengubah semantik gate.

**Saran perbaikan** (opsional, karena disengaja):

1. **Jurnal plan algo** (bukan individual slice):
   ```
   A|<engine>|<kind>|<total_qty>|<slices>|<interval_ms>|<next_idx>|<ts_ns>
   D|<engine>|<ts_ns>   (done/cancelled)
   ```

2. **Pada recovery**: reload plan, tapi **default ke cancelled** (`entries_paused = true` sudah menjamin gate). Operator harus explicitly resume.

3. **Benefit**: operator bisa melihat di log bahwa ada plan yang terpotong, dan memutuskan apakah perlu kirim ulang sisa slice.

**Kompleksitas**: Low (~1 hari). Dampak minimal karena default-cancel.

---

### R-10: `venue_stats` SOR hanya in-memory

**Masalah**: `VenueStats` di `std::map<uint32_t, VenueStats>` ([sor.hpp](file:///c:/workspace/hft-platform/include/hft/sor.hpp#L29-L36)) kembali ke default setelah restart.

**Saran perbaikan**:

1. **Persist ke JSON** secara periodik (mis. setiap 60s dan saat shutdown):
   ```cpp
   void save_venue_stats(const std::string& path,
                         const std::map<uint32_t, VenueStats>& stats);
   bool load_venue_stats(const std::string& path,
                         std::map<uint32_t, VenueStats>& stats);
   ```
   Path: `state/venue_stats.json`.

2. **Decay factor**: saat loading, terapkan decay pada skor lama (mis. 50% weight) agar venue yang performanya berubah tidak selamanya tersandera skor historis.

3. **Expose di metrics**: `hft_venue_fill_ratio{venue="..."}`, `hft_venue_rtt_ms{venue="..."}` agar bisa di-monitor Grafana.

**Kompleksitas**: Low (~0.5-1 hari).

---

### R-11: Order book 10 level tanpa checksum

**Masalah**: `OrderBook::kDepth = 10` ([order_book.hpp#L32](file:///c:/workspace/hft-platform/include/hft/order_book.hpp#L32)). Cukup untuk momentum saat ini tapi tidak untuk strategi yang butuh depth analysis.

**Saran perbaikan**:

1. **Template-kan depth**: `OrderBook<int Depth = 10>` agar bisa diperbesar per-strategi tanpa mengubah hot-path default.

2. **Sequence checksum** (opsional): track last-applied sequence per-simbol, dan warn jika ada gap:
   ```cpp
   uint64_t last_seq_ = 0;
   void apply(const DepthUpdate& u, uint64_t seq) {
       if (seq != 0 && seq != last_seq_ + 1)
           ++seq_gaps_;
       last_seq_ = seq;
       // existing logic...
   }
   ```

3. **Exchange-provided checksum** (venue-dependent): jika venue mengirim book checksum di FIX field custom, verify setelah apply.

**Kompleksitas**: Low (~1 hari untuk template; Medium jika tambah checksum).

---

## Prioritas 4 — Tooling & Coverage

### R-03: TFWE v2 reader belum ada

**Masalah**: `seal_tick_record` dan `open_tick_record` sudah ada di [tick_crypto.cpp](file:///c:/workspace/hft-platform/src/persistence/tick_crypto.cpp#L167-L196), tapi **tidak ada tool CLI** yang membaca file `.tfx` terenkripsi.

**Saran perbaikan**:

1. **Buat `tools/read_tfx.cpp`** (atau tambah mode ke `hft_backtest`):
   ```cpp
   // Pseudo-code:
   FILE* f = fopen(argv[1], "rb");
   char magic[4]; fread(magic, 1, 4, f);
   if (memcmp(magic, "TFWE", 4) == 0) {
       // read version(u32), session_start(u64), iv(16 bytes)
       TickKey key;
       load_or_create_tick_key(key_path, key);
       uint64_t seq = 0;
       uint8_t sealed[96];
       while (fread(sealed, 1, 96, f) == 96) {
           uint8_t plain[64];
           if (!open_tick_record(key, iv, seq++, sealed, plain))
               { fprintf(stderr, "tampered at record %llu\n", seq-1); break; }
           TickRecord* r = reinterpret_cast<TickRecord*>(plain);
           // output CSV or binary
       }
   }
   ```

2. **Output format**: CSV dengan header `receive_ns,exchange_ns,venue_id,symbol,bid,ask,bid_size,ask_size`.

3. **Tambahkan ke CMakeLists.txt** sebagai target `hft_read_tfx`.

4. **Test**: buat encrypted tfx kecil, decode, verify round-trip.

**Kompleksitas**: Low (~0.5-1 hari). Semua primitif sudah ada.

---

### R-12: Backend ONNX opsional, fallback JSON

**Masalah**: Tanpa `HFT_HAS_ONNX`, model `.onnx` tidak bisa dieksekusi ([ml_backend.hpp](file:///c:/workspace/hft-platform/include/hft/ml_backend.hpp#L17-L20)). Fallback ke `.json` sibling.

**Saran perbaikan**:

1. **CMake `find_package(onnxruntime)`** sudah ada (di-toggle `HFT_ENABLE_ONNX`). Tambahkan **CI step** yang build **dengan** ONNX dan menjalankan test model:
   ```yaml
   # .github/workflows/ci.yml
   - name: Build with ONNX
     run: cmake -DHFT_ENABLE_ONNX=ON -Donnxruntime_ROOT=... && cmake --build ...
   ```

2. **Startup warning** yang lebih jelas jika model `.onnx` diminta tapi backend tidak tersedia:
   ```cpp
   if (status.fell_back)
       printf("WARNING: ONNX backend unavailable, using JSON fallback. "
              "Build with -DHFT_ENABLE_ONNX=ON for production.\n");
   ```

3. **Dokumentasi** di [usage.md](file:///c:/workspace/hft-platform/docs/usage.md): tambahkan bagian "Building with ONNX Runtime" dengan instruksi download/install.

**Kompleksitas**: Low (~0.5 hari).

---

### R-13: Test coverage 39.3%, target 95%

**Masalah**: Gate CI di 30%, jauh dari 95%. Area tanpa coverage: reporting, SOR, reconciliation, compliance export, algo slicing, fanout.

**Saran perbaikan** — prioritas test berdasarkan risiko:

| Urutan | Area | File | Test yang perlu ditambah |
|---|---|---|---|
| 1 | **SOR routing** | [sor.hpp](file:///c:/workspace/hft-platform/include/hft/sor.hpp) | Route best venue, split 60/40, stale quote rejection, latency/health penalty |
| 2 | **Recovery reconciler** | [recovery.cpp](file:///c:/workspace/hft-platform/src/execution/recovery.cpp) | Adopt, close_unknown, drop_stale, torn journal lines, empty journal |
| 3 | **AccountFanout** | [account_fanout.hpp](file:///c:/workspace/hft-platform/include/hft/account_fanout.hpp) | Entry mirror, close ticket translation, skipped followers, partial fills |
| 4 | **Compliance chain** | [compliance.cpp](file:///c:/workspace/hft-platform/src/compliance/compliance.cpp) | Append+verify round-trip, tampered line detection, comma sanitization |
| 5 | **Algo planner** | [algo_executor.hpp](file:///c:/workspace/hft-platform/include/hft/algo_executor.hpp) | TWAP equal split, VWAP triangular profile, remainder distribution, edge cases |
| 6 | **OrderBook** | [order_book.hpp](file:///c:/workspace/hft-platform/include/hft/order_book.hpp) | Insert/change/delete, full-book eviction, microprice, imbalance |
| 7 | **Tick crypto** | [tick_crypto.cpp](file:///c:/workspace/hft-platform/src/persistence/tick_crypto.cpp) | Seal+open round-trip, tamper detection, key wrap/unwrap |

**Strategi ratchet**:
```python
# tools/coverage_gate.py — naikkan bertahap:
# Sprint 1: 30 → 45 (SOR + recovery + compliance)
# Sprint 2: 45 → 60 (fanout + algo + orderbook)
# Sprint 3: 60 → 75 (tick crypto + main.cpp unit extraction)
# Sprint 4: 75 → 90+ (integration tests, edge cases)
```

**Rekomendasi arsitektural**: Extract logic dari `main.cpp` (2152 baris) ke testable units. `main.cpp` saat ini berisi business logic yang sulit di-unit-test karena tightly coupled.

**Kompleksitas**: High (ongoing, multi-sprint).

---

### R-15: Clock offset tanpa disiplin PTP

**Masalah**: `ClockGuard` ([compliance.hpp#L100–L120](file:///c:/workspace/hft-platform/include/hft/compliance.hpp#L100-L120)) tracking median offset, tapi tidak ada koreksi aktif. Hanya `breached()` check.

**Saran perbaikan** (in-repo):

1. **Expose offset ke metrics dan UI**:
   ```cpp
   gauge("hft_clock_offset_ms", clock_guard.median_offset_ms());
   gauge("hft_clock_breached", clock_guard.breached(max_ms) ? 1 : 0);
   ```

2. **Gate entries saat clock breach**: di `main.cpp` dekat `entries_enabled` logic:
   ```cpp
   const bool clock_ok = !clock_guard.breached(cfg.max_clock_offset_ms);
   const bool entries_enabled = sys_conn && rec_done && ready_since != 0 && clock_ok && ...;
   ```

3. **Config**: tambah `"max_clock_offset_ms": 500` di config JSON (default disabled = 0).

4. **Alert compliance**: log alert dan tulis `ComplianceEvent(kind=4)` saat clock breach terdeteksi.

**Kompleksitas**: Low (~0.5 hari).

---

## Ringkasan Estimasi

| Risiko | Kompleksitas | Estimasi |
|---|---|---|
| R-01 (TwoLeg pair journal) | Medium-High | 2-3 hari |
| R-02 (Fanout recovery) | Medium | 2 hari |
| R-05 (Resting order persist) | Low-Medium | 1-2 hari |
| R-06 (Hash anchor) | Medium | 2-3 hari |
| R-04 (EA HMAC) | Medium | 2-3 hari |
| R-14 (Report rate-limit) | Low | 0.5 hari |
| R-08 (FIX gap + resub) | Low | 1 hari |
| R-09 (Algo journal) | Low | 1 hari |
| R-10 (Venue stats persist) | Low | 0.5-1 hari |
| R-11 (Book depth template) | Low | 1 hari |
| R-03 (TFX reader) | Low | 0.5-1 hari |
| R-12 (ONNX CI) | Low | 0.5 hari |
| R-13 (Test coverage) | High | Multi-sprint |
| R-15 (Clock gate) | Low | 0.5 hari |
| **Total** | | **~16-21 hari kerja** |

> [!TIP]
> **Quick wins** yang bisa diselesaikan dalam 1 hari dan langsung meningkatkan keamanan/stabilitas:
> R-14 (rate-limit), R-15 (clock gate), R-10 (venue stats), R-03 (TFX reader).
