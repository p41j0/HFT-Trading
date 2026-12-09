# P0-c — Validasi model pair (gerbang go/no-go), 2026-12-09

Ruang lingkup: EURUSD MT5 Exness (venue A) ↔ cTrader ICMarkets (venue B), pair
hasil `align_streams.py`. Tujuan: memutuskan apakah cross-venue ML gate (C)
layak diaktifkan. **Kesimpulan: TIDAK (no-go).**

## Metode
- Data: `ticks/EURUSDm.csv` (11.8 jt baris, Jan–Des 2026) dan
  `ticks/EURUSDcTrader.csv` (7.5 jt). Pair 30 hari: 1–30 Jun 2026.
- Aligner: offset diestimasi = 0 s, tidak ada pergeseran jam.
- Evaluasi: walk-forward per hari (latih semua hari sebelumnya, uji hari itu),
  net-of-cost = fee 8 pt + margin (konvergen ≥ 10 pt), 8→11 fitur (termasuk
  sub-tick: latency, log-latency, tick interval, momentum gap).
- AUC dihitung rank-based; subsampling `--stride` untuk kecepatan.

## Temuan kritis: kebocoran yang menipu
Percobaan pertama (30 hari) memberi AUC **0.652, 26/26 hari > 0.55** — terlalu
bagus. Investigasi menemukan **bug aligner**: `receive_ns` ditulis = timestamp
B untuk setiap baris, sehingga banyak tick A yang memetakan ke tick B yang sama
menghasilkan **548.029 dari 1.047.010 baris ber-timestamp duplikat**. Ini
merusak urutan waktu trainer dan membiarkan label horizon **bocor** antar
train/test → AUC palsu.

Perbaikan: baris memakai waktu tick A sendiri (monoton, unik). Duplikat turun
ke ~584. Commit `1ebd39b`.

## Hasil setelah perbaikan (jujur)
30 hari, net-of-cost ≥10 pt, stride 10:

| Sesi | mean AUC | min | maks | hari > 0.55 |
|---|---|---|---|---|
| Asia | 0.508 | 0.433 | 0.552 | 1/22 |
| London | 0.497 | 0.448 | 0.572 | 2/22 |
| Overlap | 0.495 | 0.352 | 0.597 | 2/22 |
| NY | 0.491 | 0.397 | 0.564 | 2/8 |
| Late | 0.507 | 0.269 | 0.632 | 8/19 |
| **Semua** | **0.509** | 0.446 | 0.593 | **4/26** |

## Kontrol anti-kebocaran
- Skor naif (gap_ab − gap_ba) pada label asli: AUC **0.502**.
- Label diacak (distribusi sama): AUC **0.494** (≈0.5).
Keduanya ≈ acak → tidak ada kebocoran yang tersisa, dan tidak ada daya prediksi.

## Keputusan gerbang
Kriteria lulus (semua harus terpenuhi): AUC rata-rata > 0.55 **dan** ≥90% hari
> 0.52, bootstrap CI bawah > 0.50, net-of-cost, ≥2 sesi konsisten.
**Tidak ada yang terpenuhi.** AUC rata-rata 0.509, hanya 4/26 hari > 0.55.

**Go/no-go: NO-GO.** Gate ML tetap **OFF** di semua config produksi. Data &
tooling valid; alpha tidak ada pada pasangan/horizon/biaya ini.

## Pelajaran
1. AUC yang "terlalu bagus" adalah red flag; verifikasi waktu/duplikasi wajib
   sebelum mempercayai hasil.
2. Aligner kini menulis waktu A (bukan B) dan tidak mengulang B; duplikat
   nyaris nol.
3. Net-of-cost diwujudkan lewat ambang konvergensi (fee+margin), bukan
   pengurangan konstan yang saling menghapus.

## Langkah riset berikutnya (bila ingin mengejar edge)
- Data lebih panjang (30 hari sudah cukup untuk menyimpulkan "tidak ada" pada
  horizon 60 tick; coba horizon jauh lebih panjang/lebih pendek secara
  sistematis, bukan cherry-pick).
- Fitur kausal baru: deviasi dari fair value per venue, imbalance buku bila ada,
  latensi antar-leg yang sebenarnya (bukan delta baris).
- Pasangan lain yang likuiditasnya lebih tumpang-tindih.
- Gerbang tetap: lulus SEMUA kriteria di atas, di LUAR sampel.
