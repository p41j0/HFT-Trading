# Rencana: melengkapi ML gate (C) sebelum/tanpa menunggu sampel besar

Status kode saat ini (commit 63f1276): skorer inline + gate TwoLeg selesai,
default OFF, teruji. Validasi model pada sampel besar tetap syarat #1 sebelum
live. Di luar itu, berikut hal-hal yang **menurut pemeriksaan kode belum ada**
atau belum aman. Diurutkan berdasarkan risiko, bukan kemudahan.

Prinsip tetap (AGENTS.md): satu batch = satu commit; build + ctest setelah tiap
batch; tidak menyentuh shm/wire beku; default perilaku tak berubah tanpa opt-in;
semua fitur/param per simbol.

## 0. Ringkasan prioritas

| # | Item | Kenapa (bukti kode) | Risiko jika dilewati |
|---|---|---|---|
| P0 | Paritas backtest↔live untuk gate | `apps/backtest/main.cpp` membangun `TwoLegSpreadStrategy` **tanpa** `ml_gate_model` (baris ~600-640) | Model bisa terlihat bagus di backtest tapi gate tak pernah jalan; atau sebaliknya |
| P0 | Observability veto (journal + metrics) | grep `ml_veto`/`vetoed`: hanya ada di strategi; **tidak** ada di journal/metrics/UI | Tak bisa mengukur dampak gate di live; buta apakah model membantu |
| P0 | Validasi model pada sampel besar | AUC ~0.55–0.59 pada 4 hari; gerbang belum lulus | Mengaktifkan gate = bertaruh pada noise |
| P1 | Guard staleness leg untuk skorer | `pair_verdict` memakai `venue_quotes` apa adanya; tak ada cek `ts_ns` basi | Verdict dihitung dari quote usang → entry salah |
| P1 | Fitur latensi konsisten (lokal vs aligner) | scorer pakai delta tick lokal; aligner pakai `dt_a_us` per-baris | Distribusi fitur beda → model tak cocok saat live |
| P1 | Threshold & kalibrasi kelas | Label timpang; `threshold=1.0` sembarang | Veto terlalu agresif/pasif |
| P2 | Reload model tanpa restart | model dimuat sekali saat start | Iterasi model lambat; tak bisa A/B |
| P2 | A/B & fallback (gate vs tanpa gate) | tidak ada jalur pembanding live | Tak bisa memutuskan gate layak |
| P2 | Dataset builder satu-perintah (semua hari/sesi) | aligner `--days` ada; belum ada skrip orkestrasi | Persiapan data manual, rawan salah |
| P3 | Dokumentasi config + contoh | key baru belum terdokumentasi di README config | Operator salah set |

## 1. P0 — Paritas backtest ↔ live (gate)

**Tujuan:** backtest harus menjalankan gate yang SAMA dengan live, agar angka
backtest bermakna.

**Perubahan**
- `apps/backtest/main.cpp`: baca `<SYM>.ml_gate_model`; jika ada, muat `MlModel`
  (validasi `layout=="pair"` & 11 bobot), buat `PairScorerState`, dan sebelum
  `on_tick` per tick dua-venue, panggil `pair_verdict` lalu `set_ml_verdict`
  (persis alur `main.cpp`). Default off bila key absen.
- Reuse `include/hft/pair_scorer.hpp` (tak ada duplikasi logika).

**Gate:** build; `ctest`; backtest dua-leg dengan & tanpa `ml_gate_model`
menghasilkan jumlah entry berbeda (gate off = identik dengan sebelumnya).

**Rollback:** revert commit; backtest kembali tanpa gate.

## 2. P0 — Observability veto

**Tujuan:** bisa mengukur berapa entry diveto gate dan dampaknya.

**Perubahan**
- Journal: catat `ML_VETO` (symbol, kind, gap_pts) saat `last_candidate_vetoed()`
  transisi true. **Jangan** ubah format journal lama (append baris baru).
- Metrics (non-beku): hitung `ml_gate_vetoes_total`, `ml_gate_allows_total` per
  engine (atomic), ekspos di log/Prometheus teks. **Jangan** ubah `UiSnapshot`
  beku; bila perlu tampil di UI, pakai jalur meta yang sudah ada.
- Print ringkas berkala (throttled) `gate allow/veto` agar terlihat di log.

**Gate:** build; ctest; jalankan replay dengan gate on/off dan lihat counter
bertambah; 14/14 config valid.

**Rollback:** revert; hanya menambah observability, tak mengubah keputusan.

## 3. P0 — Validasi pada sampel besar (gerbang keras)

**Tujuan:** memutuskan apakah gate layak diaktifkan, dengan bukti statistik.

**Perubahan (tooling)**
- Jalankan `align_streams.py --days N` (N mis. 30–60) untuk EURUSD (data EURUSDm
  sejak Jan) dan/atau XAUUSD, per sesi.
- `eval_pair.py`: tambahkan ringkasan **per simbol & per sesi** lintas banyak
  hari + bootstrap CI AUC + **kurva akurasi vs threshold** (untuk memilih
  `threshold`, bukan 1.0 sembarang).
- Simpan laporan ke `docs/pipeline/.../pair-eval-<date>.md` (angka + tanggal +
  hash data).

**Gerbang lulus (harus SEMUA):**
1. AUC rata-rata > 0.55 **dan** ≥90% hari > 0.52.
2. AUC CI-bootstrap 95% batas bawah > 0.50.
3. Net-of-cost: label memakai biaya nyata (spread+komisi per simbol).
4. Stabilitas lintas sesi: minimal 2 sesi konsisten (bukan satu sesi saja).

**Jika gagal:** jangan aktifkan gate; iterasi fitur (mis. deviasi dari fair
value per venue, kondisional sesi) — dicatat sebagai riset lanjutan.

## 4. P1 — Guard staleness & sinkronisasi dua leg

**Perubahan**
- Sebelum `pair_verdict`, tolak (allow netral / atau veto sesuai kebijakan)
  bila salah satu leg `ts_ns` lebih tua dari `ml_max_leg_age_ms` (config baru,
  per simbol). Ini mencegah skor dari quote usang.
- Pastikan urutan: verdict dihitung SETELAH `venue_quotes` di-update untuk tick
  ini (sudah benar di `main.cpp`).

**Gate:** unit test — leg basi → verdict ditolak/kembali netral; config
validasi rentang.

## 5. P1 — Konsistensi fitur latensi (train vs live)

**Masalah:** aligner menghasilkan `dt_a_us` (selisih antarbaris di file), sedangkan
live memakai delta tick lokal. Distribusi bisa berbeda.

**Perubahan**
- Definisikan **satu definisi latensi** dan pakai di ketiga tempat (aligner,
  trainer, scorer). Opsi: latensi = `tick_now − leg_a.ts_ns` (umur leg), diukur
  dari `receive_ts_ns` masing-masing leg — tersedia di live (`VenueQuote.ts_ns`)
  dan bisa direkonstruksi saat merge.
- Tambah test paritas: dua quote sintetis → `build_pair_features` == nilai yang
  dihitung trainer pada baris yang sama.

**Gate:** test paritas lulus; model terlatih ulang dengan definisi baru.

## 6. P1 — Kalibrasi threshold

**Perubahan**
- `eval_pair.py`: sweep threshold; laporkan precision/recall/expectancy bersih.
- Pilih `threshold` yang memaksimalkan expectancy net-of-cost, bukan akurasi.
- Tulis `threshold` ke model JSON.

**Gate:** laporan menunjukkan threshold terpilih & expectancy > 0 pada data uji.

## 7. P2 — Reload & A/B

- `ml_gate_model` reload aman (mtime check, swap atomik) → iterasi tanpa restart.
- Mode bayangan: hitung verdict & catat **tanpa** memblokir (shadow mode), untuk
  membandingkan PnL gate vs tanpa gate di live sebelum mengaktifkan veto.
- Gate per simbol dengan kill-switch runtime (config/override).

## 8. P2 — Dataset builder satu perintah

- Skrip `tools/build_pair.sh`/`.py`: ekspor MT5 + cTrader, align multi-hari,
  validasi, lalu train — satu perintah, output ke `ticks/` & `models/`.
- Menghindari kesalahan manual (mis. lupa `--point`, salah simbol).

## 9. P3 — Dokumentasi & contoh

- `config/README` atau doc: `<SYM>.ml_gate_model`, `PairScorerState` window,
  definisi latensi, cara melatih, gerbang lulus.
- Satu config contoh `twoleg` + gate di `config/` (default tetap off di config
  produksi; contoh terpisah).

## 10. Urutan eksekusi yang saya sarankan

```
P0-a Paritas backtest gate      (kecil, cepat, membuka pengukuran)
P0-b Observability veto         (kecil)
P0-c Validasi sampel besar      (data-heavy; menentukan go/no-go)
P1-a Guard staleness            (kecil, mencegah entry salah)
P1-b Konsistensi latensi        (menyentuh fitur; retrain)
P1-c Kalibrasi threshold        (tooling)
P2-a Reload + shadow mode       (opsional, sebelum live)
P2-b Dataset builder            (ergonomi)
P3   Dokumentasi
```

Aturan gerbang global: **gate tidak diaktifkan di config produksi** sampai P0-c
lulus. Shadow mode (P2-a) dianjurkan sebagai langkah antara sebelum veto nyata.

## 11. Yang TIDAK perlu (hindari over-engineering)

- Proses skorer terpisah / IPC sekarang (data sudah in-proc).
- Backend non-linear (Treelite) untuk gate ini: kontrak linear cukup untuk
  veto biner; tambah hanya bila fitur terbukti butuh non-linearitas.
- Menyentuh `UiSnapshot`/wire beku untuk menampilkan veto; pakai metrics/meta.
