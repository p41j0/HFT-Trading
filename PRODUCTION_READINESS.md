# Production Readiness — hft-platform (v1, 2026-12-10)

Status: **BELUM production-ready**. Dokumen ini adalah gerbang: apa yang sudah
lulus, apa yang belum, dan utang yang diterima secara eksplisit.

## 1. Ringkasan
- Audit money-path (Fase A) selesai — 7 temuan; 4 diperbaiki (MP-01..04),
  3 adalah perilaku benar (catatan).
- Build & unit/CI hijau, tetapi **belum ada uji end-to-end DEMO** dan
  **belum ada uji restart/crash** yang dijalankan operator pada akun demo.
- Utang diterima: **ML gate NO-GO**, **ONNX OFF (opt-in)**.

## 2. Gerbang lulus (harus SEMUA ✓ sebelum live)
| # | Gerbang | Status |
|---|---|---|
| G1 | Build Release 0 error + ctest 8/8 (root) | ✓ |
| G2 | `--check-config` 14/14 exit 0 | ✓ |
| G3 | CI 7 job hijau (msvc, gcc, asan, coverage, chaos, fuzz, onnx) | ✓ (repo) |
| G4 | Money-path audit MP-01..MP-04 ditutup | ✓ |
| G5 | **Uji end-to-end DEMO** (engine+UI+EA, order→fill nyata di demo) | ✗ **BELUM** |
| G6 | **Uji restart/crash** saat order tertunda (idempotensi recovery) | ✗ **BELUM** |
| G7 | Coverage money-path terukur (target ≥ 70%) | ✗ belum diukur |
| G8 | Uji akun DEMO ≥ N hari sebelum live | ✗ BELUM |

**Keputusan: gate G5–G8 wajib dilakukan operator sebelum uang nyata.**

## 3. Perbaikan yang sudah diterapkan (audit)
| ID | Isi | Commit |
|---|---|---|
| MP-01 | LIVE + `order_venue=stub/typo` → FATAL (tak ada fill palsu) | 21577e9 |
| MP-02 | LIVE hanya venue real (ea/cfixapi/fix/ctrader); `fok`/typo ditolak | d9247a8 |
| MP-03 | LIVE + EA wajib `EA_AUTH_TOKEN` (kecuali `EA_ALLOW_NO_AUTH=1`) | 408fdbb |
| MP-04 | Journal append `fsync/_commit` (durabilitas crash) | f7ee779 |

## 4. Kebutuhan environment (VPS)
- **OS**: Windows Server 2019/2022 x64 (UI butuh DX11) **atau** Windows 10/11 x64.
  Untuk **headless/VPS tanpa GPU**, hanya `hft_mvp.exe` + `hft_backtest.exe`
  yang relevan; `hft_ui.exe` butuh desktop session + DX11 (lihat §6).
- **VC++ 2015-2022 x64 Redistributable** (MSVCP140, VCRUNTIME140/140_1).
- **D3DCOMPILER_47.dll** untuk UI (biasanya ada via Windows Update/DirectX;
  bila tidak, sertakan dari Windows SDK atau pakai UI di mesin ber-desktop).
- Python **3.8+** (hanya untuk alat ML Lab/ekspor; opsional untuk trading).
- Koneksi: cFIX (TLS 5211) dan/atau EA bridge loopback (127.0.0.1).
- **`EA_AUTH_TOKEN`** untuk venue EA di live (wajib).

## 5. Utang yang DITERIMA (diketahui, bukan bug tersembunyi)
- **ML gate: NO-GO** (P0-c mean AUC 0.509). Gate OFF; jangan set
  `<SYM>.ml_gate_model` di produksi. Model aktif = JSON linear.
- **ONNX: OFF** (opt-in `-DHFT_ENABLE_ONNX=ON`; butuh ORT). Default JSON.
- UI panel detached = window ImGui dalam proses, bukan multi-monitor OS.
- `order_venue` default = stub; **fail-closed** di live (MP-01/02).

## 6. Catatan UI di VPS (headless)
`hft_ui.exe` memakai Win32 + DX11 — **butuh sesi desktop** (RDP/console). Di VPS
tanpa GPU/desktop, jalankan **engine saja** (`hft_mvp.exe`) sebagai Windows
Service/Task, dan kendalikan via config + journal + metrics. UI opsional.

## 7. Checklist pra-live (operator)
1. Salin `config/` pilih config live (mis. `cfix_multiasset_live.json`).
2. Set `order_venue` ke `ea`/`cfixapi` (bukan stub). Set `EA_AUTH_TOKEN`.
3. `hft_mvp.exe --config=<cfg> --check-config` → exit 0.
4. Jalankan di **akun DEMO** dulu; verifikasi order/fill nyata + journal.
5. **Uji crash**: matikan paksa saat posisi terbuka; restart; pastikan tidak
   ada order ganda (recovery) dan posisi ter-rekonsiliasi.
6. Pantau metrics (Prometheus) & journal; baru pindah ke live.

## 8. Bukti yang masih harus dilampirkan sebelum tanda tangan go-live
- Log uji DEMO (order→fill, PnL) per simbol.
- Log uji restart/crash (tidak ada duplikasi order).
- Hasil coverage money-path.
- Konfirmasi utang ML/ONNX dipahami.

**Kesimpulan:** fondasi teknis (build, tes, audit, fail-closed) siap; **go-live
menunggu G5–G8 dijalankan pada akun demo**. Dokumen ini menjadi syarat rilis.
