# Brief: Sesi Baru — Inspeksi hft-platform

## STATUS

| Item | Nilai |
|---|---|
| Status terakhir | Lead-Lag Persistence G0 approved; thin slice + preset backend + UI editor selesai; G1 pending |
| Sesi selesai | P0-a/b/c (no-go), audit, chunk 3–7, dist, recovery-test+coverage, verifikasi-baseline, catat-utang-operator, fix-start-preflight, vps-install-manual, portable-ca-bundle, strategy-program-docs, strategy-baseline-ui, per-symbol-exit-knobs, leadlag-g0-audit, leadlag-thin-slice, leadlag-thin-slice-complete, leadlag-ui-editor |
| Artefak terakhir | HEAD `072aefe` (pushed) + strategy thin slice + preset backend + UI editor (working tree) + `docs/strategy/01-lead-lag-persistence.md` v0.5 + zip `hft-portable-20261210-strategy-baseline.zip` (momentum-only, sengaja tidak memuat leadlag) |
| Commit terakhir yang diperiksa | `072aefe` (HEAD; thin slice dan docs G0 belum di-commit) |
| Catatan | Build `build_verify` Release + ctest 8/8 hijau; `cmake`/`ctest` dipakai dari VS 2022 BuildTools. Coverage terukur lokal via WSL Ubuntu 22.04 + gcov: **68.05%** total, `recovery.cpp` 99.5%, `ea_executor.cpp` 41.9%, `fix_order_session.cpp` 17.8% (lihat `PRODUCTION_READINESS.md` G7). **Gerbang go-live G5–G8 BELUM dan merupakan utang operator (user)**: uji DEMO end-to-end, restart/crash nyata, coverage money-path ≥70%, demo N hari — operator menjalankan di akun DEMO dan melaporkan hasilnya ke sesi agent untuk dicatat (§9.1). ML gate NO-GO (gate OFF), ONNX OFF (model linear JSON). FIX START: preflight UI memblokir LIVE EA tanpa `EA_AUTH_TOKEN` (pesan aksi) + menampilkan baris FATAL engine di panel; build/ctest 8/8. VPS live TLS: akar masalah `third_party/ca-bundle.crt` tidak ikut paket portable; `tools/make_portable.ps1` kini menyalinnya dan zip baru memuatnya. MT5 wajib Allow WebRequest `127.0.0.1` + Algo Trading. Perubahan sesi sebelumnya di-commit (fix START, manual VPS, script portable). **Program Strategy Trading**: `docs/strategy/PROGRAM.md` (12 kandidat backlog, WIP=1, gate G0–G5), `TEMPLATE.md`, dan spec `01-lead-lag-persistence.md` (Draft, G0 pending). Belum ada implementasi strategi; dokumen bebas nama simbol; perubahan docs ini belum di-commit. **Strategy Baseline UI (sesi ini)**: parameter exit yang dulu global (time stop, trailing, breakeven, smart close, broker bracket, close-gap, exit spread gate, protect-SL) kini per-simbol di override schema dan UI; grouping/tag [G]/[E]/[X]/[1L]/[2L]/[ADV]; field mengikuti exit mode; tabel punya scroll; engine memakai knob per-simbol tersebut. Visual check: tpsl, momentum, combined_gap TwoLeg, broker bracket/trailing terlihat; build Release + ctest 8/8. UI demo live (PID engine 19844). Perubahan baseline sudah di-commit dan di-push (`6240b9d`, `072aefe`). **Lead-Lag G0**: approved; thin slice `LeadLagPersistenceStrategy` ditambahkan di belakang flag `leadlag_persistence_enabled` (default off), config-only tanpa UI; persistensi fast-print + window, quote-age, cost buffer, hard time stop lewat `close_after_sec`, dan lead-decay exit. `build_release` + ctest 8/8 hijau; `--check-config` semua config repo exit 0; flag-off untuk `engines=leadlag_persistence` exit 2. G1 dataset/replay belum dimulai. **Lead-Lag thin slice selesai di level kode**: warning review (no-quote decay, metric tradable, spread gate) diperbaiki; RTTI exit digate by stg_type; preset backend parse/serialize/validate/build didukung; UI editor tetap belum. Build Release + ctest 8/8; config flag-off/on tetap 2/0. **UI editor Lead-Lag** ditambahkan: tipe tetap config-only, field persist/slippage/quote-age/lead-decay/TP-SL/time-stop, status feature flag; visual check via config sementara. Perubahan kode/docs belum di-commit. |

Aturan pembaruan: setiap sesi WAJIB mengubah baris tabel di atas sebelum
ditutup (status, sesi selesai, artefak, commit, catatan). Jika sesi gagal di
tengah jalan karena error snapshot, biarkan status apa adanya dan tulis
"terputus: <langkah>" di kolom Catatan.

Dokumen ini adalah titik awal untuk sesi baru. Baca ini dulu, lalu lanjutkan ke
bagian yang Anda butuhkan. Jangan memutar ulang riwayat sesi lama.

## Backlog (belum dikerjakan)

- **Strategi "selisih harga" — perubahan arah (2026-12-09).** Platform kini
  fokus HANYA ke edge cross-venue (selisih harga). `ml_alpha` **pensiun sebagai
  entry** (ML = gate `<SYM>.ml_gate_model`); single-venue (meanrev/rangefade/
  microrev/vwaprev/imbalance) & `hidden` pensiun dari dispatch (kelas tetap untuk
  test); `leadlag` dialias ke momentum. `--check-config` menolak tipe pensiun.
  ML Lab diubah ke alur GATE pair: **dua CSV venue → Align (`align_streams.py`)
  → Train (`train_pair.py`) → `models/<SYM>_pair.json` → `<SYM>.ml_gate_model`**.
- **P1/P2 ML gate — DITUNDA (menunggu model lulus gerbang).** P0-c (validasi
  sampel besar) = **NO-GO** (mean AUC 0.509, lihat
  `p0c-pair-validation-20261209.md`), jadi gate tetap OFF. Sisa pekerjaan yang
  relevan hanya bila kelak ada pasangan/fitur yang lulus:
  - **P1 staleness guard**: tolak verdict bila `VenueQuote.ts_ns` salah satu leg
    lebih tua dari `<SYM>.ml_max_leg_age_ms` (config per simbol).
  - **P1 konsistensi latensi**: definisikan satu definisi latensi (umur leg dari
    `receive_ts_ns`) dipakai aligner+trainer+scorer; tambah test paritas.
  - **P1 kalibrasi threshold**: sweep threshold di `eval_pair.py`, pilih
    expectancy net-of-cost, tulis ke model (bukan 1.0 sembarang).
  - **P2 reload + shadow mode**: reload model saat file berubah; hitung verdict
    & catat TANPA memblokir sebelum veto nyata.
  - **P2 dataset builder**: satu perintah export+align+train (sebagian sudah di
    ML Lab: Align+Train).
  - **P3 docs**: dokumentasikan `ml_gate_model` & gerbang lulus.
- **Data training per simbol.** `tools/train_linear_alpha.py` (Ridge
  + standardisasi, offline) siap; tab UI **ML Lab** punya Train (dengan
  **Validate dataset**), Model-status, Evaluate. **Eksportir tick MT5**
  `connectors/mt5/MqlTickExport.mq5` (CopyTicksRange → CSV `receive_ns,symbol,
  bid,ask`) sudah dibuat & terkompilasi 0 error; nama output kini
  `<SYM>_<SERVER>_<YYYYMMDD-HHMMSS>.csv` (tak menimpa antar-broker/ekspor ulang);
  jalankan di terminal MT5 untuk menghasilkan CSV, lalu **Validate dataset** di
  ML Lab sebelum Train. Cache `.tkc/ticks.dat` MT5 **tidak** di-parse langsung
  (proprietary). cTrader: ekspor lewat Data Export. Catatan: CopyTicksRange hanya
  mengembalikan tick NYATA yang tersimpan broker — file kecil = history tick real
  minim, bukan dipalsukan.
- **ml_alpha di Tab/instance (dibahas sesi berikutnya).** Jalur tab
  (`build_preset_engine`, `preset.strategy=="ml_alpha"`) saat ini membangun
  `MlAlphaStrategy` **hanya** dengan `(venue, symbol, point, model, lot, window)`
  — jadi parameter M1 (`ml_gap_horizon_ticks`/`ml_gap_label_points`) dan M5
  (`kalman_q`/`kalman_r`) **diabaikan** untuk tab, meski key-nya per-simbol dan
  sudah divalidasi. Perlu keputusan: baca dari `cfg.raw` per-simbol di jalur tab
  (tanpa menambah field ke preset `schema=1` yang beku), atau semantik khusus
  tab. Jalur engine per-simbol & backtest penuh sudah lengkap.
- **Pemilih strategi per-tab.** Saat ini `<SYM>.engines` read-only di UI
  (config-only per AGENTS.md). ml_alpha tampil sebagai opsi tapi belum bisa
  di-toggle dari UI; mengaktifkannya menuntut keputusan (tulis config? preset
  field baru?).

## 0. Konteks

Error sebelumnya pada sesi lama:

```
invalid DeepSeek snapshot: malformed input at position 370:
unexpected DSML structural marker in invocation header
```

Penyebab: payload snapshot terpotong di tengah blok tool-call. Bukan bug kode
repo, bukan `--check-config`, bukan build/test. Solusi: mulai sesi baru di
direktori ini.

## 1. Aturan kerja (wajib)

Ikuti `AGENTS.md` di root repo. Ringkasnya:

- Jalankan semua test dari **root repo**, bukan dari `build_release/`.
- Gate kanonik: `cmake --build build_release --config Release` lalu
  `ctest --test-dir build_release -C Release --output-on-failure`.
- 8 suite ctest: `core, provider_registry, strategy_instance,
  connection_catalogue, connector_catalogue, roadmap, stop_acceptance,
  pair_start_acceptance`. Dua suite terakhir men-spawn engine dan memakai port
  loopback — jangan jalankan saat ada engine live.
- Jangan menyentuh kontrak beku: `hft_ui_bridge_v2`, `hft_ui_meta_v1`
  (frozen), `hft_ui_bridge_v3`/`trades`/`symbols`/`schedule` (additive),
  wire EA (`ORDER| REPORT| AUDIT| ...`), key config JSON, format journal
  `O| C| P| S| R| A| D|`, preset `schema=1`, `TFW1`.
- Jangan sentuh `third_party/**`, `assets/**`, build output.
- Satu batch = satu tujuan = satu commit.
- Jangan pernah mencetak `CFIXAPI_PASSWORD`, `HFTFEED_PASSWORD`, `EA_AUTH_TOKEN`,
  `METRICS_TOKEN`, `HFT_ANCHOR_PRIVATE_KEY`.
- Jika dokumen dan `ci.yml` berbeda, percaya `ci.yml` + source.

## 2. Pembagian sesi

Kerjakan satu sesi per baris tabel. Jangan gabungkan.

| Sesi | Fokus | Keluaran |
|---|---|---|
| S-A | Build & test baseline | baseline report |
| S-B | Review file/bagian tertentu | tabel temuan |
| S-C | Rencana refactor dari temuan | plan file |
| S-D | Eksekusi satu batch refactor | satu commit |

Urutan: S-A → S-B → S-C → S-D. Tiap sesi memperbarui blok STATUS di atas.
Jika sesi gagal, buat sesi baru dengan prompt yang sama, kan membaca STATUS
untuk melanjutkan.

## 3. Prompt siap pakai per sesi

### S-A — Baseline build & test

```
Repo: C:\workspace\hft-platform. Baca AGENTS.md dan
docs/pipeline/2026-12/next-session-brief.md dulu; cek blok STATUS.
Tugas (read-only, tanpa edit source):
1. cmake --build build_release --config Release
2. ctest --test-dir build_release -C Release --output-on-failure
3. Jalankan hft_mvp --config=<cfg> --check-config untuk setiap config/*.json,
   catat exit code per file.
4. Laporkan: status build, hasil per suite, kegagalan yang sudah dikenal,
   dan warning /W4 baru.
Tulis hasil ke docs/pipeline/2026-12/baseline-<YYYYMMDD>.md.
Perbarui blok STATUS di next-session-brief.md sebelum selesai.
Jangan mengubah file source.
```

### S-B — Review satu area

```
Repo: C:\workspace\hft-platform. Baca AGENTS.md dan
docs/pipeline/2026-12/next-session-brief.md dulu; cek blok STATUS.
Tinjau HANYA area: <path/file>.
Fokus: <mis. jalur uang src/risk + src/execution; kontrak shm/wire/config key;
hot-path alokasi; fail-closed; secret hygiene; testability>.
Keluaran: tabel ID | severity (H/M/L) | file:line | bukti | dampak | usul perbaikan.
Tulis ke docs/pipeline/2026-12/review-<slug>-<YYYYMMDD>.md.
Perbarui blok STATUS di next-session-brief.md sebelum selesai.
Jangan mengubah file source.
```

### S-C — Rencana refactor

```
Repo: C:\workspace\hft-platform. Baca AGENTS.md dan
docs/pipeline/2026-12/next-session-brief.md dulu; cek blok STATUS.
Masukan: docs/pipeline/2026-12/<review>.md.
Buat rencana refactor bertahap: per batch = compile + test sendiri,
daftar kontrak yang disentuh, rollback, kriteria lulus.
Identifikasi bagian yang memicu Agent Architect (god-file, siklus dependensi,
duplikasi, testability, kopling wire) versus fix lokal.
Tulis ke docs/pipeline/2026-12/plan-<slug>.md.
Perbarui blok STATUS di next-session-brief.md sebelum selesai.
```

### S-D — Eksekusi satu batch

```
Repo: C:\workspace\hft-platform. Baca AGENTS.md dan
docs/pipeline/2026-12/next-session-brief.md dulu; cek blok STATUS.
Ikuti docs/pipeline/2026-12/plan-<slug>.md batch <X> SAJA.
Sebelum mulai: git status, pastikan working tree diketahui.
Setelah selesai: build, suite terkait + ctest penuh jika core tersentuh,
--check-config bila parsing berubah.
Satu commit, pesan menyebut batch dan perilaku.
Perbarui blok STATUS di next-session-brief.md sebelum selesai.
```

## 4. Cara menghindari error snapshot terulang

- Batasi ukuran tool result: baca potongan file (offset/limit), jangan dump
  seluruh file besar seperti `src/main.cpp`.
- Jangan kirim prompt baru setelah balasan yang terpotong di tengah tool-call;
  kirim prompt mandiri ("lanjut dari langkah X").
- Simpan setiap temuan ke file di `docs/pipeline/2026-12/` supaya sesi
  berikutnya tidak perlu memutar riwayat.
- Jika sesi mulai gagal, **/compact** atau mulai sesi baru dari brief ini.

## 5. Titik pemeriksaan cepat

- Config contoh live: `config/multileg_xauusd_live/multileg_xauusd_live.json`,
  `config/cfix_multiasset_live.json`.
- Replay backtest: `hft_backtest.exe <config> <ticks>` dari root repo;
  laporan di `state/reports/`.
- Chaos: `python tools\chaos_test.py --engine build_release\Release\hft_mvp.exe
  --config config\chaos_replay.json`.
- Coverage gate: `tools/coverage_gate.py` (floor 60 per `ci.yml`, bukan 30).
