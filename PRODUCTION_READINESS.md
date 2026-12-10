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
| G6 | **Uji restart/crash** saat order tertunda (idempotensi recovery) | ✗ **BELUM** — primitif journal/reaper/plan sudah di-unit-test; uji proses restart nyata belum |
| G7 | Coverage money-path terukur (target ≥ 70%) | ✗ terukur **68.05%** total (`recovery.cpp` 99.5%, `ea_executor.cpp` 41.9%, `fix_order_session.cpp` 17.8%) |
| G8 | Uji akun DEMO ≥ N hari sebelum live | ✗ BELUM |

**Keputusan: gate G5–G8 wajib dilakukan operator sebelum uang nyata.**

Catatan G7 (2026-12-10): diukur lokal lewat WSL Ubuntu 22.04 + gcov —
`cmake -B build_cov -DCMAKE_BUILD_TYPE=Debug -DHFT_COVERAGE=ON`, `ctest`,
`python3 tools/measure_coverage.py build_cov`. MSVC tidak menyediakan gcov, jadi
sebelumnya angka hanya keluar di CI. Suite acceptance (`stop`/`pair_start`)
di-skip di Linux (`if(WIN32)`), sehingga angka ini setara job coverage CI
(floor 60). Gap terbesar ada di jalur wire/order: `ea_executor.cpp` dan
`fix_order_session.cpp`.

## 3. Perbaikan yang sudah diterapkan (audit)
| ID | Isi | Commit |
|---|---|---|
| MP-01 | LIVE + `order_venue=stub/typo` → FATAL (tak ada fill palsu) | 21577e9 |
| MP-02 | LIVE hanya venue real (ea/cfixapi/fix/ctrader); `fok`/typo ditolak | d9247a8 |
| MP-03 | LIVE + EA wajib `EA_AUTH_TOKEN` (kecuali `EA_ALLOW_NO_AUTH=1`) | 408fdbb |
| MP-04 | Journal append `fsync/_commit` (durabilitas crash) | f7ee779 |

## 4. Kebutuhan environment (VPS) — detail

### 4.1 Sistem operasi
- **Windows Server 2019 x64** atau **Windows Server 2022 x64** (disarankan), ATAU
  **Windows 10/11 x64**. Arsitektur **wajib x64** (build ini x64).
- Windows Server Core (tanpa GUI) **boleh untuk engine**, tetapi **tidak** untuk
  UI (lihat 4.4). Jika memakai Server Core, jalankan `hft_mvp.exe` sebagai
  service/headless; jangan menjalankan `hft_ui.exe`.

### 4.2 Runtime Visual C++ (WAJIB dipenuhi — pilih salah satu)
Build memakai **dynamic CRT** (`/MD`); exe mengimpor:
`MSVCP140.dll`, `VCRUNTIME140.dll`, `VCRUNTIME140_1.dll` (+ `api-ms-win-crt-*`).
Ada **dua cara** memenuhinya — **cukup salah satu**:
1. **App-local (disarankan, sudah dibundel).** Zip portable menyertakan DLL CRT
   (msvcp140/vcruntime140/dll) **di samping exe**. Selama file `.dll` itu tetap
   di folder yang sama dengan `hft_mvp.exe`, engine jalan **tanpa** instalasi
   system-wide. **Jangan hapus/ memindah DLL tersebut.**
2. **Install VC++ Redistributable (bila app-local dihapus/diinginkan global).**
   Jalankan `vc_redist.x64.exe` (ikut di zip bila dibangun dengan
   `-WithRedistributable`) dengan **Run as administrator**, lalu **restart**.
   Ini memasang runtime ke `System32` untuk semua aplikasi.

Verifikasi cepat setelah pasang:
```
where.exe msvcp140.dll     # atau cukup jalankan hft_mvp.exe --help / --check-config
```

### 4.3 DirectX 11 / D3DCompiler (HANYA untuk UI)
`hft_ui.exe` memakai Direct3D 11 dan mengimpor `D3DCOMPILER_47.dll`. Zip
menyertakan `D3DCompiler_47.dll` **di samping exe** sehingga UI tetap jalan di
Windows bersih tanpa DirectX SDK. Bila file itu dihapus dan sistem belum punya,
UI akan gagal start (`D3DCOMPILER_47.dll not found`) — kembalikan file tersebut
atau perbarui DirectX/Windows.

### 4.4 Desktop vs headless
- **Engine (`hft_mvp.exe`)**: **tidak** butuh desktop/GPU. Aman di VPS headless.
- **UI (`hft_ui.exe`)**: butuh **sesi desktop interaktif** (RDP atau console)
  dan **DirectX 11** (GPU/ driver WARP). Di VPS tanpa desktop, UI **tidak** akan
  tampil — kendalikan lewat config, journal, dan metrik Prometheus.

### 4.5 Python (OPSIONAL — hanya untuk alat offline)
ML Lab, ekspor tick (`zticks_export.py`), align/train (`align_streams.py`,
`train_pair.py`), `fit_ou_theta.py` memerlukan **Python 3.8+** (stdlib saja;
numpy **tidak** wajib). **Tidak** diperlukan untuk menjalankan trading.

### 4.6 Jaringan & akun
- **cFIX / cTrader**: koneksi keluar TLS ke host (mis. port 5211). Pastikan
  firewall keluar mengizinkan. Host **live** tidak boleh mengandung "demo"
  (lihat guard live/stub di §4.8).
- **EA MT5/MT4 bridge**: engine **mendengarkan loopback `127.0.0.1`** pada
  `ea_port` (default 21003). EA di terminal MT5 di mesin yang **sama**
  menghubung ke `127.0.0.1:21003`. Tak diekspos ke jaringan luar.
- **Akun**: DEMO untuk uji (G5–G8). Kredensial password **tidak** ditaruh di
  config/CLI; lewat Connections store (DPAPI) atau env (`CFIXAPI_PASSWORD`,
  `EA_AUTH_TOKEN`).

### 4.7 `EA_AUTH_TOKEN` (WAJIB bila `order_venue=ea` di live)
Venue EA mengautentikasi perintah ORDER/REPORT dengan token dari env
`EA_AUTH_TOKEN` (harus **sama** dengan yang di EA). Tanpanya, engine **menolak**
start di live (kecuali `EA_ALLOW_NO_AUTH=1` untuk host tunggal tepercaya).
Set permanen: `setx EA_AUTH_TOKEN "..."` lalu buka shell baru.

### 4.8 Yang ditegakkan engine (jangan dilanggar)
- **Live + venue stub (atau `order_venue` tak dikenal/typo seperti `fok`)** →
  **FATAL exit 2** (tak ada fill palsu).
- **Live hanya venue nyata**: `ea`, `cfixapi`, `fix`, `ctrader`.
- **Live EA tanpa token** → FATAL (kecuali opt-out).
- **Journal fsync** per append (Durabilitas crash). Matikan dengan
  `HFT_JOURNAL_SYNC=0` bila perlu.

## 5. Cara instal & pakai di VPS — langkah demi langkah

> Prasyarat: VPS Windows x64 dengan akses admin (untuk service & redist).

### 5.1 Ekstrak & verifikasi integritas
1. Salin `hft-portable-<versi>.zip` ke VPS (mis. `C:\hft-portable.zip`).
2. Verifikasi SHA256 (opsional tapi disarankan):
   ```
   Get-FileHash C:\hft-portable.zip -Algorithm SHA256
   ```
   Bandingkan dengan isi `hft-portable-<versi>.zip.sha256`.
3. Ekstrak ke folder tetap, mis. `C:\hft`:
   ```
   Expand-Archive C:\hft-portable.zip -DestinationPath C:\hft
   ```
   Pastikan semua `.exe` dan `.dll` (CRT + D3DCompiler) berada **di `C:\hft`**.

### 5.2 Pasang runtime (pilih salah satu)
- **App-local**: tidak perlu apa-apa — DLL CRT sudah di `C:\hft`.
- **Global**: jalankan `C:\hft\vc_redist.x64.exe` sebagai admin, restart VPS.

### 5.3 Validasi config (WAJIB sebelum start)
```
cd C:\hft
.\hft_mvp.exe --config=config\mvp_config.json --check-config
```
Harus **exit 0** tanpa baris `FATAL`/`unknown config key`. Ulangi untuk config
yang akan dipakai (mis. `config\cfix_multiasset_live.json`).

### 5.4 Uji DEMO (gerbang G5) — jalankan engine di latar depan
Pilihan paling sederhana:
```
.\scripts\run-engine.ps1 -ConfigPath ..\config\mvp_config.json
```
Atau langsung:
```
.\hft_mvp.exe --config=config\mvp_config.json
```
Yang harus diamati:
- `SYSTEM ready`, feed tersambung, entri/exit terjadi, `logs\` bertambah,
  `state\*.journal` tercatat.
- Pada akun **DEMO** dengan EA: pastikan order **benar-benar** muncul di
  terminal MT5 (bukan stub). Hentikan dengan **Ctrl+C**.

### 5.5 Uji restart/crash (gerbang G6)
1. Saat ada posisi terbuka / order tertunda, **hentikan paksa** engine
   (Task Manager → End task, atau `Stop-Process -Name hft_mvp -Force`).
2. Jalankan lagi dengan config yang sama.
3. Periksa `logs\` dan `state\*.journal`: **tidak boleh ada order ganda**;
   posisi direkonsiliasi dari journal + snapshot broker. Jika ada duplikasi →
   **JANGAN lanjut live**; laporkan.

### 5.6 Konfigurasi LIVE
1. Edit **salinan** `config\cfix_multiasset_live.json`:
   - `order_venue`: `"ea"` (MT5) atau `"cfixapi"` (cTrader). **Bukan** `"stub"`.
   - Profil/akun/kredensial sesuai broker (password via Connections store DPAPI).
   - Host **live** (tidak mengandung "demo").
2. Set token EA (bila EA):
   ```
   setx EA_AUTH_TOKEN "<token-sama-dengan-EA>"
   ```
   Buka PowerShell baru agar env terpakai.
3. Validasi ulang (§5.3) lalu jalankan. Untuk headless, pasang sebagai service
   (§5.7).

### 5.7 Pasang sebagai Windows Service (headless, auto-restart)
Dari PowerShell **elevated**:
```
cd C:\hft\scripts
.\install-service.ps1 -ConfigPath ..\config\cfix_multiasset_live.json -EaToken "<token>"
```
Yang dilakukan skrip:
- Membuat service `HFTEngine` (auto start) menjalankan
  `C:\hft\hft_mvp.exe --config=<config>`.
- (Bila `-EaToken`) menyetel **machine env** `EA_AUTH_TOKEN`.
- Mengatur **failure recovery** (restart 5 dtk, 3x).
Cek status:
```
sc.exe query HFTEngine
Get-Content C:\hft\logs\*.log -Tail 50 -Wait
```
Hentikan/hapus:
```
.\uninstall-service.ps1 -ServiceName HFTEngine
```

### 5.8 (Opsional) UI
Di mesin dengan **desktop** (RDP/console):
```
.\hft_ui.exe
```
Di VPS headless: **jangan** menjalankan UI (tidak ada desktop/DX11). Pantau via
`logs\`, journal, dan endpoint metrik Prometheus (bila `metrics_port` di-set).

### 5.9 Gerbang akun DEMO ≥ N hari (G8)
Sebelum uang nyata, jalankan di akun **DEMO** selama periode yang Anda tetapkan
(mis. 3–7 hari), memantau: order→fill nyata, PnL, recovery, tidak ada order
ganda, tidak ada stale feed yang lolos gate. Baru pindah ke akun live.

### 5.10 Bila bermasalah
- `FATAL config` saat start: baca pesannya; biasanya `order_venue` salah/`stub`
  di live, host demo/live salah, atau `EA_AUTH_TOKEN` kosong.
- UI tak muncul: pastikan sesi desktop + `D3DCompiler_47.dll` ada.
- DLL hilang: jangan hapus DLL di folder exe; atau pasang `vc_redist.x64.exe`.


## 6. Utang yang DITERIMA (diketahui, bukan bug tersembunyi)
- **ML gate: NO-GO** (P0-c mean AUC 0.509). Gate OFF; jangan set
  `<SYM>.ml_gate_model` di produksi. Model aktif = JSON linear.
- **ONNX: OFF** (opt-in `-DHFT_ENABLE_ONNX=ON`; butuh ORT). Default JSON.
- UI panel detached = window ImGui dalam proses, bukan multi-monitor OS.
- `order_venue` default = stub; **fail-closed** di live (MP-01/02).

## 7. Catatan UI di VPS (headless)
`hft_ui.exe` memakai Win32 + DX11 — **butuh sesi desktop** (RDP/console). Di VPS
tanpa GPU/desktop, jalankan **engine saja** (`hft_mvp.exe`) sebagai Windows
Service/Task, dan kendalikan via config + journal + metrics. UI opsional.

## 8. Checklist pra-live (operator)
1. Salin `config/` pilih config live (mis. `cfix_multiasset_live.json`).
2. Set `order_venue` ke `ea`/`cfixapi` (bukan stub). Set `EA_AUTH_TOKEN`.
3. `hft_mvp.exe --config=<cfg> --check-config` → exit 0.
4. Jalankan di **akun DEMO** dulu; verifikasi order/fill nyata + journal.
5. **Uji crash**: matikan paksa saat posisi terbuka; restart; pastikan tidak
   ada order ganda (recovery) dan posisi ter-rekonsiliasi.
6. Pantau metrics (Prometheus) & journal; baru pindah ke live.

## 9. Bukti yang masih harus dilampirkan sebelum tanda tangan go-live
- Log uji DEMO (order→fill, PnL) per simbol.
- Log uji restart/crash (tidak ada duplikasi order).
- Hasil coverage money-path.
- Konfirmasi utang ML/ONNX dipahami.

### 9.1 Utang operator (G5–G8) — dicatat 2026-12-10
G5–G8 **bukan** pekerjaan agent headless: operator (pemilik akun demo)
menjalankan uji di terminal broker/akun DEMO, lalu melaporkan hasilnya ke sesi
agent untuk dicatat di dokumen ini. Status per 2026-12-10: **BELUM dijalankan**.

| # | Kewajiban operator | Bukti yang dilampirkan | Status |
|---|---|---|---|
| G5 | Uji end-to-end DEMO (engine+UI+EA; order→fill nyata, bukan stub) | log engine, journal `state/*.journal`, bukti order di MT5/cTrader, PnL per simbol | belum |
| G6 | Uji restart/crash saat posisi terbuka / order tertunda | log restart, journal tanpa order ganda, hasil rekonsiliasi posisi | belum |
| G7 | Coverage money-path ≥ 70% (terukur 68.05%) | laporan coverage (`tools/measure_coverage.py`), fokus `ea_executor.cpp`/`fix_order_session.cpp` | belum |
| G8 | Jalankan akun DEMO ≥ N hari (N ditetapkan operator, mis. 3–7) | rekap harian fill/PnL/recovery/stale-feed gate | belum |

Aturan pencatatan: setiap hasil gerbang dicatat dengan tanggal, konfigurasi/akun
yang dipakai (tanpa kredensial), dan artefak bukti. Jangan mengubah status gate
menjadi ✓ tanpa bukti yang dapat diperiksa.

**Kesimpulan:** fondasi teknis (build, tes, audit, fail-closed) siap; **go-live
menunggu G5–G8 dijalankan pada akun demo**. Dokumen ini menjadi syarat rilis.
