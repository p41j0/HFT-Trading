# Instalasi `C:\hft` di VPS Windows

Status: 2026-12-10
Ruang lingkup: memasang paket portable hft-platform di `C:\hft` pada VPS
Windows, menyiapkan MT5 EA bridge, dan menjalankan engine/UI dengan aman.

Dokumen ini melengkapi `docs/runbook.md` dan `README-PORTABLE.md` di dalam zip.
Semua path di bawah mengasumsikan instalasi di `C:\hft`.

## 0. Ringkasan arsitektur

- Engine: `C:\hft\hft_mvp.exe` (bisa headless, atau diluncurkan UI).
- UI: `C:\hft\hft_ui.exe` (butuh sesi desktop/RDP; opsional).
- MT5 feeder: `MqlPriceFeeder` → `127.0.0.1:20003` (SLOW quotes).
- MT5 executor: `MqlTradeExecutor` → `127.0.0.1:21003` (order/report).
- cFIX/cTrader: TLS keluar ke host broker (mis. `live.cfixapi.com:5211`).
- TLS membutuhkan `C:\hft\third_party\ca-bundle.crt`.
- Live EA membutuhkan `EA_AUTH_TOKEN` yang sama dengan `InpAuthToken` EA.

MT5 **harus berjalan di VPS yang sama** dengan engine agar `127.0.0.1`
mencapai listener yang benar. Jika MT5 di mesin lain, `InpHost` harus diubah
ke IP VPS dan firewall dibuka — tidak disarankan lewat internet.

## 1. Prasyarat

- Windows Server 2019/2022 x64 (atau Windows 10/11 x64), akses Administrator.
- Sesi RDP/console untuk UI dan MT5.
- Jam Windows sinkron (gate `clock` memakai UTC).
- Outbound ke host broker/cFIX (443/5211 sesuai broker).
- MT5 terminal dan akun yang akan dipakai.
- Zip portable terbaru yang **memuat** `third_party/ca-bundle.crt`.
- Kredensial cFIX/cTrader dan (untuk live EA) token EA. Jangan simpan secret
  di config atau repo.

## 2. Siapkan paket di VPS

1. Salin `hft-portable-<tanggal>-<sha>.zip` ke VPS.
2. Verifikasi checksum dengan file `.sha256` yang menyertainya. Jangan lanjut
   jika hash berbeda.
3. Extract ke `C:\hft` (hindari folder bersarang seperti
   `C:\hft\hft-portable-...`).
4. Periksa layout minimum:
   - `hft_mvp.exe`, `hft_ui.exe`, DLL runtime, `vc_redist.x64.exe` (jika ada)
   - `config\`, `models\`, `assets\`, `connectors\`, `tools\`, `scripts\`
   - `third_party\ca-bundle.crt` (ukuran ±229 KB)
   - `state\`, `logs\`, `ticks\` (boleh kosong)
5. Jika `third_party\ca-bundle.crt` tidak ada (zip lama), salin dari repo
   `third_party\ca-bundle.crt` ke `C:\hft\third_party\ca-bundle.crt`, atau
   set `HFT_CA_BUNDLE` ke path absolut file tersebut.

## 3. Siapkan MT5 di VPS

1. Install dan login ke terminal MT5 di VPS.
2. Buka **Tools → Options → Expert Advisors**:
   - centang **Allow algorithmic trading**;
   - centang **Allow WebRequest for listed URL** dan tambahkan `127.0.0.1`.
   Tanpa whitelist ini EA gagal dengan err 4014 dan bridge tidak connect.
   (MT5 memakai socket native; “Allow DLL imports” tidak diperlukan untuk EA
   MT5 ini.)
3. Copy EA dari paket ke terminal:
   - sumber: `C:\hft\connectors\mt5\MqlPriceFeeder.ex5` dan
     `MqlTradeExecutor.ex5`;
   - tujuan: `%APPDATA%\MetaQuotes\Terminal\<instance>\MQL5\Experts\`.
   Gunakan `.ex5` terbaru dari paket; jika ragu, compile ulang `.mq5` di
   MetaEditor.
4. Pastikan simbol yang diperdagangkan ada di **Market Watch**.
5. Attach **MqlPriceFeeder** ke chart simbol tersebut:
   - `InpHost = 127.0.0.1`
   - `InpPort = 20003`
6. Attach **MqlTradeExecutor** ke chart yang sama:
   - `InpHost = 127.0.0.1`
   - `InpPort = 21003`
   - `InpSymbolOverride` kosong (pakai simbol chart)
   - `InpAuthToken` = token yang sama dengan `EA_AUTH_TOKEN` (khusus live)
7. Aktifkan **Algo Trading** di toolbar terminal.
8. Verifikasi di tab **Experts**:
   - `CONNECTED to 127.0.0.1:20003` (feeder)
   - `CONNECTED to 127.0.0.1:21003` (executor)
   - tidak ada `err 4014`, `err 5272`, atau `AUTH FAILED`.

## 4. Buat profil akun di UI

Profil disimpan di
`C:\Users\<user>\AppData\Local\hft-platform\profiles\` dan password-nya
DPAPI-encrypted. **Jangan menyalin folder profil dari mesin lain**; DPAPI
terikat user/mesin. Buat ulang di VPS.

1. Jalankan `C:\hft\hft_ui.exe` dari sesi RDP.
2. **Connections → MT5**: isi nama profil, feeder `20003`, executor `21003`,
   login/server terminal. Simpan.
3. **Connections → cTrade**: isi host, port, TLS, SenderCompID, TargetCompID,
   SenderSubID, Username (553), dan password. Gunakan **Test TCP** lalu
   **Test FIX logon**. Baca output di panel atau `C:\hft\state\fix_probe.log`.
4. Profil bernama menang atas config saat START. Pastikan profil yang dipilih
   adalah profil yang benar.

## 5. Environment variable

Untuk live EA:

- `EA_AUTH_TOKEN` harus sama persis dengan `InpAuthToken` pada executor.
  Set lewat **System Properties → Environment Variables** (User atau Machine),
  lalu buka shell/UI baru. Service perlu di-restart.
- `METRICS_TOKEN` opsional untuk endpoint metrik.
- `HFT_CA_BUNDLE` opsional jika CA bundle tidak berada di
  `C:\hft\third_party\ca-bundle.crt`.

Jangan menaruh token/password di file config, repo, atau argumen command line.

## 6. Periksa config engine

File utama: `C:\hft\config\cfix_multiasset_live.json` (atau config lain yang
dipilih). Periksa:

- `mode`, `cfix_host`, `cfix_quote_port` + TLS;
- `cfix_sender_comp_id`, `cfix_target_comp_id`, `cfix_username`;
- `cfix_symbol` harus sejajar indeks dengan `symbols`;
- `slow_tcp_port = 20003`, `ea_port = 21003`, `order_venue = "ea"`;
- `symbols` dan `symbol_map` sesuai nama simbol terminal.

Validasi dari `C:\hft`:

```powershell
.\hft_mvp.exe --config=config\cfix_multiasset_live.json --check-config
```

Exit `0` dan tanpa FATAL berarti config terbaca. Untuk melihat nilai efektif
(termasuk profil yang menang):

```powershell
.\hft_mvp.exe --config=config\cfix_multiasset_live.json --print-effective
```

## 7. Jalankan engine

1. Pastikan tidak ada `hft_ui`/`hft_mvp` lama yang masih berjalan.
2. Jalankan `hft_ui.exe` dari `C:\hft`, lalu **Strategy Trading → START TRADING**.
   Engine anak akan berjalan dengan CWD `C:\hft` dan membuka 20003/21003.
3. Verifikasi:
   - FAST cFIX `FRESH` dan tps terisi;
   - SLOW EA bridge `FRESH` dan tps terisi;
   - tidak ada `LAST FATAL`;
   - AUDIT menunjukkan `ea audit :21003`/symbol list;
   - entries aktif setelah cooldown/recovery selesai.
4. Jika memakai service headless:

```powershell
.\scripts\install-service.ps1 -ConfigPath ..\config\cfix_multiasset_live.json -EaToken "<token>"
```

Catatan service: `sc.exe` tidak mengatur working directory. Karena CA bundle
dan path relatif diselesaikan terhadap CWD, set `HFT_CA_BUNDLE` ke path absolut
dan pastikan path state/log memakai lokasi yang diinginkan. Log service ada di
`C:\hft\logs`.

## 8. Log dan troubleshooting

| Gejala | Periksa | Tindakan |
|---|---|---|
| `CA bundle parse failed: third_party/ca-bundle.crt` | `C:\hft\third_party\ca-bundle.crt` | Copy file (±229 KB) atau set `HFT_CA_BUNDLE` |
| EA log `err 4014` | MT5 Options → Experts | Tambahkan `127.0.0.1` ke Allow WebRequest |
| EA log `err 5272` | Listener engine | Start engine lebih dulu; cek `netstat` 20003/21003 |
| `EA AUTH FAILED` | `InpAuthToken` vs `EA_AUTH_TOKEN` | Samakan token, restart engine/EA |
| FAST `FRESH`, SLOW `NEVER` | Feeder 20003 | Attach/connect `MqlPriceFeeder` |
| `TERMINAL LIST UNAVAILABLE` | Feeder belum connect | Ketik venue symbol manual sementara |
| `RECOVERY` / entries gated | `C:\hft\state\` journal | Rekonsiliasi posisi; jangan hapus journal sembarangan |
| Profil password gagal | DPAPI user/mesin | Buat ulang profil di VPS via UI |

File log utama:

- UI/engine: `C:\Users\<user>\AppData\Local\hft-platform\engine_ui_last.log`
- Probe FIX: `C:\hft\state\fix_probe.log`
- MT5 Experts:
  `%APPDATA%\MetaQuotes\Terminal\<instance>\MQL5\Logs\YYYYMMDD.log`
- Service: `C:\hft\logs\`

## 9. Update dan rollback

1. STOP engine.
2. Backup `C:\hft\config`, `C:\hft\state`, dan (jika perlu) folder profil.
3. Extract paket baru ke folder baru, atau ganti binary/dokumen sambil
   mempertahankan config dan state.
4. Jalankan `--check-config`, START, dan verifikasi FAST/SLOW.
5. Simpan zip lama untuk rollback. Jangan menimpa state/journal secara buta.

## 10. Checklist keamanan

- 20003/21003 hanya loopback; jangan diekspos ke internet.
- RDP dibatasi (VPN/IP allowlist), firewall aktif.
- Token dan password tidak ada di config/repo/argv.
- Profil DPAPI tidak disalin antar mesin/user.
- Demo end-to-end dan restart/crash test lulus sebelum uang nyata (G5–G8).

## 11. Checklist singkat

- [ ] Zip diverifikasi checksum dan di-extract ke `C:\hft`.
- [ ] `third_party\ca-bundle.crt` ada.
- [ ] MT5 di VPS, Algo Trading ON, `127.0.0.1` di Allow WebRequest.
- [ ] Feeder 20003 dan executor 21003 attach; log `CONNECTED`.
- [ ] Profil MT5/cTrade dibuat ulang di VPS; Test FIX berhasil.
- [ ] `EA_AUTH_TOKEN` = `InpAuthToken` (live).
- [ ] `--check-config` exit 0.
- [ ] FAST dan SLOW `FRESH`; AUDIT terlihat; entries aktif.
- [ ] Log/troubleshooting dipahami; zip lama disimpan.
