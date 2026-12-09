# Fase A — Audit money-path (read-only), 2026-12-10

Scope: jalur yang bisa kehilangan uang — eksekusi order, risk, protect, recovery,
wire EA/FIX, config/override. Tanpa mengubah kode. HEAD `c15a359`.

## Peta modul (money-path)

| Modul | File | Peran |
|---|---|---|
| Eksekusi EA | `src/execution/ea_executor.cpp` | TCP order venue ke EA MT4/5; parse ORDER/REPORT/POS/AUDIT |
| Eksekusi cFIX | `src/execution/fix_order_session.cpp`, `src/execution/fix_gateway.cpp` | FIX 4.4 order session |
| Eksekusi stub | `src/execution/fix_gateway.cpp` (`MarketFokGateway`) | **synthetic fills** (offline) |
| Risk | `src/risk/risk_manager.cpp` | daily loss, pos limit, rate, spacing |
| Protect (S8) | `include/hft/protect.hpp`, wire `PROTECT|` | bracket broker-side, BE/trail |
| Recovery/journal | `src/execution/recovery.cpp` | order/position journal, crash recovery |
| Posisi | `src/risk/position.cpp` | book net/pair |
| Config/override | `src/config/*`, `src/main.cpp` | validasi, fail-closed |

## Temuan

| ID | Sev | file:line | Bukti | Dampak | Usul |
|---|---|---|---|---|---|
| MP-01 | **P1** | `include/hft/config.hpp:129` + `src/main.cpp:4334` | `order_venue` default `"stub"`; `venue=&gateway` (MarketFokGateway) default. `fix_gateway.cpp:8-28` **mensintesis FILLED** tanpa mengirim order. | Jika config lupa `order_venue`, engine mode live tetap "mengisi" order **palsu** (tak sampai broker) tanpa FATAL. Uang nyata ≠ PnL yang terlihat. | Fail-closed: bila `mode` live/cfix **dan** `order_venue=="stub"` → `FATAL` di start. |
| MP-02 | **P2** | `fix_gateway.cpp:12` | `TODO(Phase-1): encode a real FIX 4.4 NewOrderSingle` — stub selalu synthesize. | Jalur order via gateway FOK belum real (hanya EA/cfixapi yang nyata). Bukan bug selama live pakai ea/cfixapi, tapi harus eksplisit. | Dokumentasikan; tolak `order_venue=fok` di live. |
| MP-03 | **P2** | `ea_executor.cpp:275-286`, `:660` | `ea_auth_matches` return **true bila token kosong**; `authed_ = auth_token_.empty()`. | Tanpa token, siapa pun di host yang bisa konek loopback bisa mengirim ORDER. Mitigasi: bind **127.0.0.1** (`:477`). | Set token default non-kosong untuk live; atau WARN saat token kosong di mode live. |
| MP-04 | **P3** | `recovery.cpp:9-19` | `append_line` = `ofstream(...,app)+flush()`; **tanpa fsync/FlushFileBuffers**. | Crash/OS restart tepat setelah order bisa kehilangan baris journal terakhir → recovery tak tahu order tertunda. | Panggil `FlushFileBuffers` pada fd journal (perlu handle native), atau dokumentasikan jendela risiko. |
| MP-05 | **P3** | `risk_manager.cpp:34-83` | `check()` tak menaikkan counter; `record_accept()` dipanggil **hanya setelah** kirim (`main.cpp:9846`). `validate()` (yang menaikkan) **tidak** dipakai jalur normal. | Desain benar (tidak double-count). Catat agar tak "diperbaiki" jadi bug. | Tidak ada aksi (kecuali tambah komentar eksplisit). |
| MP-06 | **P3** | `risk.hpp:17` | `min_order_spacing_sec` default **120**. | Exit/SL **tidak** memakai risk spacing (bypass `is_sl_exit`), jadi SL tetap bisa keluar; tapi TP menunggu spacing. Perlu dipastikan exit tak terblokir saat darurat. | Verifikasi: pastikan semua jalur exit (SL/gap/money) menandai `is_sl_exit` (sudah: `main.cpp:9013,9069,9099,9133`). |
| MP-07 | **P3** | `types.hpp:33-115` | `parse_px/parse_lots` pakai unsigned accumulation (no UB), `parse_lots` menolak sub-micro tail. | Parsing wire tahan input hostile — **baik**. | Tidak ada aksi. |

## Yang terbukti BENAR (jangan diubah tanpa alasan)
- Parsing wire (EA REPORT/POS) pakai integer-eksak, unsigned wrap (no UB), validasi id numerik, batas akumulasi (`kAccLimit`).
- `RiskManager` memisahkan `check` vs `record_accept`; counter hanya naik setelah kirim.
- EA bind **loopback-only** (`127.0.0.1`).
- Protect hanya memperbaiki level (tak pernah melemahkan), dengan ambang step (anti-flood).
- Journal append-only; parser mengabaikan tipe tak dikenal (aman untuk `G|`).
- Exit (SL/gap/money) menandai `is_sl_exit` → bypass hold; TP menunggu spacing.

## Prioritas perbaikan (untuk Fase B)
1. **MP-01 (P1)**: fail-closed live+stub — **wajib** sebelum production.
2. MP-03 (P2): token EA wajib/WARN di live.
3. MP-02 (P2): dokumentasi/stub guard untuk `fok`.
4. MP-04 (P3): durability journal (fsync) atau dokumentasi jendela.
5. MP-05/06/07: catatan, tanpa perubahan fungsional.

## Baseline metrik
- Test suites: **8** (core, provider_registry, strategy_instance, connection_catalogue, connector_catalogue, roadmap, stop_acceptance, pair_start_acceptance).
- CI jobs: **7** (windows-msvc, linux-gcc, sanitize, coverage, chaos-ea, fuzz, onnx).
- Config: **14** JSON, semua `--check-config` exit 0.
- Utang tercatat: ML gate **NO-GO** (P0-c AUC 0.509), ONNX **OFF** (opt-in).

## Catatan jujur
Audit ini berbasis pembacaan kode statis + pemahaman kontrak; **belum** menjalankan uji live/demo end-to-end, belum mengukur coverage per-modul, dan belum fuzz input wire secara khusus. Temuan MP-01 adalah yang paling berdampak dan paling murah diperbaiki.
