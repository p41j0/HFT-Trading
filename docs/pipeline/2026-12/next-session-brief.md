# Brief: Sesi Baru — Inspeksi hft-platform

## STATUS

| Item | Nilai |
|---|---|
| Status terakhir | Selesai: batch 1–7 + M0–M5 + seed model; di-push |
| Sesi selesai | S-A, S-B, S-C, S-D (1–7), M1, M2 (a,b), Fix #1/#2, M3, M4, M5, seed-models |
| Artefak terakhir | commit a9c484b (docs) / a3382bb (seed model) — pushed ke origin/main |
| Commit terakhir yang diperiksa | a9c484b |
| Catatan | Semua rencana tertutup. Terakhir: M5 edb5c21 (Kalman scalar, Treelite ditunda), a3382bb seed model per-simbol + resolver portabel (Linux lowercase), a9c484b docs. Audit akhir: build_release di-relink (0 error, warning hanya kelas pre-existing), ctest 8/8, 14/14 config valid, semua key ML baru (`ml_model/ml_gap_*/kalman_*/ou_theta`) per-simbol & terdaftar di schema. **Backlog**: ml_alpha di Tab (jalur preset abaikan M1/M5) — bahas sesi siguiente. |

Aturan pembaruan: setiap sesi WAJIB mengubah baris tabel di atas sebelum
ditutup (status, sesi selesai, artefak, commit, catatan). Jika sesi gagal di
tengah jalan karena error snapshot, biarkan status apa adanya dan tulis
"terputus: <langkah>" di kolom Catatan.

Dokumen ini adalah titik awal untuk sesi baru. Baca ini dulu, lalu lanjutkan ke
bagian yang Anda butuhkan. Jangan memutar ulang riwayat sesi lama.

## Backlog (belum dikerjakan)

- **Data training per simbol.** `tools/train_linear_alpha.py` (Ridge
  + standardisasi, offline) siap; tab UI **ML Lab** punya Train (dengan
  **Validate dataset**), Model-status, Evaluate. **Eksportir tick MT5**
  `connectors/mt5/MqlTickExport.mq5` (CopyTicksRange → CSV `receive_ns,symbol,
  bid,ask`) sudah dibuat & terkompilasi 0 error; jalankan di terminal MT5 untuk
  menghasilkan `ticks/<SYM>.csv`, lalu **Validate dataset** di ML Lab sebelum
  Train. Cache `.tkc/ticks.dat` MT5 **tidak** di-parse langsung (proprietary).
  cTrader: ekspor lewat Data Export. Catatan: CopyTicksRange hanya mengembalikan
  tick NYATA yang tersimpan broker — file kecil = history tick real minim, bukan
  dipalsukan.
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
