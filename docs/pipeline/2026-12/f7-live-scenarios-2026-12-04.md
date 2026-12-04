# F7 (extended) — Live four-scenario ORDER cycles (2026-12-04)

Follow-up to F7/F8: real ORDER round trips for the four connection topologies
requested on the live demo terminals. `min_gap=0` (enter at once), `close_after_sec`
backstop, `max_runtime` 30–35 s. Every run is followed by a broker `AUDIT` to
prove flat.

## Venue map (probed read-only: feeder 35=W stream + executor SPEC)

| Port feeder / exec | Account / terminal | Native XAUUSD | Digits / point | fills policy |
|---|---|---|---|---|
| 20003 / 21003 | TradeQuo-Demo MT5 (Finex) | `XAUUSDs` | 2 / 0.01 | fok |
| 20004 / 21004 | ICMarketsSC-Demo MT5 (Dupoin) | `XAUUSD` | 2 / 0.01 | ioc |
| 20005 / 21005 | MT4-B (Exness login 70711965) | `XAUUSD` | 2 / 0.01 | — |
| 20006 / 21006 | Exness-Trial9 MT4 (Octa) | `XAUUSD` | **3 / 0.001** | — |

cFIX quote leg = IC Markets `demo.cfixapi.com` (XAUUSD = SecurityID 41).

## Results

### Scenario 1 — OneLeg Fast(cFIX IC) vs Octa MT4 Exness-Trial9  — PASS
Config `config/drills/live_s1_fast_vs_octa_mt4.json` (+`--mt4-profile-a=MT4-A`).
```
SPEC  [XAUUSD/A] digits=3 point=0.001 ...      (matches "XAUUSD 3 digit")
EXEC FILLED id=1000000 @3725.663 -> pos=0.01
EXEC FILLED id=1000001 @3725.665 -> pos=0.00
```
Journal `O|XAUUSD|1078696476` → `C|XAUUSD|1078696476`. AUDIT 21006 =
`AUDITEND|XAUUSD|0|0.00` (flat). 3-digit gold handled from the EA SPEC; config
`XAUUSD.point=0.001` and alias map `XAUUSD=XAUUSD`.

### Scenario 2 — TwoLeg MT5 (TradeQuo) vs MT5 (ICMarketsSC) — PASS
Config `config/drills/live_s2_twoleg_mt5_mt5.json` (`--mt5-profile-a=MT5-A`, `--mt5-profile-b="MT5 B"`).
```
SPEC [XAUUSD/A] digits=2 point=0.01 (XAUUSDs)   SPEC [XAUUSD/B] digits=2 point=0.01 (XAUUSD)
FILLED A @3722.11 / FILLED B @3722.12  -> PAIR locked 1000000/2000000
CLOSE combined_gap both -> A pos=0.00 +$0.21, B pos=0.00 -$0.24
```
Both legs flat; net -$0.03 (pair spread).

### Scenario 3 — TwoLeg MT4 vs MT4 — PASS (after assigning two distinct accounts)
First attempt was correctly refused: both saved MT4 profiles shared the Exness
account (login 70711965), and the engine enforces
`FATAL profile: legs A and B use the same broker account; TwoLeg needs two accounts`.

The terminals were then re-assigned to distinct accounts and `MT4-B.json`
updated to match reality (it was stale):
- MT4-A / 21006 / feeder 20006 = **Exness-Trial9 70711965** (Octa MT4, XAUUSD 3-digit)
- MT4-B / 21005 / feeder 20005 = **ICMarketsSC-Demo04 44980411** (FBS MT4, XAUUSD 2-digit)

Config `config/drills/live_s3_twoleg_mt4_mt4.json` (`--mt4-profile-a=MT4-A --mt4-profile-b=MT4-B`):
```
SPEC [XAUUSD/A] digits=3 point=0.001 (Exness)   SPEC [XAUUSD/B] digits=2 point=0.01 (ICMarkets)
FILLED A @3722.719 / FILLED B @3722.86  -> PAIR locked 1000000/2000000
CLOSE combined_gap both -> A pos=0.00 +$1.15, B pos=0.00 -$1.12
```
Both MT4 legs flat; per-leg digits correct (A 3dp, B 2dp). AUDIT 21005 and
21006 both `AUDITEND|XAUUSD|0|0.00`.

### Scenario 4 — TwoLeg MT5 (TradeQuo) vs MT4 (Exness) — PASS
Config `config/drills/live_s4_twoleg_mt5_mt4.json` (`--mt5-profile-a=MT5-A`, `--mt4-profile-b=MT4-A`).
```
SPEC [XAUUSD/A] digits=2 point=0.01 (XAUUSDs, MT5)
SPEC [XAUUSD/B] digits=3 point=0.001 (XAUUSD, MT4)   <- per-leg digits differ
FILLED B @3727.364 / FILLED A @3726.94 -> PAIR locked 2000000/1000000
CLOSE combined_gap both -> A pos=0.00 +$0.29, B pos=0.00 -$0.89
```
Cross-platform (MT5↔MT4) with different digits per leg resolved from each EA's
SPEC; both flat.

## Broker-flat confirmation (all four executors)

```
21003 AUDITEND|XAUUSDs|0|0.00
21004 AUDITEND|XAUUSD|0|0.00
21005 AUDITEND|XAUUSD|0|0.00
21006 AUDITEND|XAUUSD|0|0.00
```
No orphan positions on any terminal.

## Findings / notes

- **Cross-account guard works**: Scenario 3 is rejected on login/server match —
  correct TwoLeg semantics (two distinct accounts required).
- **Per-leg digits are real**: Scenario 4 resolved 2dp on MT5 and 3dp on MT4.
  The EA SPEC is the source of truth; each leg's executor frames prices at its
  own digits. The TwoLeg gap uses one `point_px` (config), so for a mixed-digit
  pair the *gap threshold* math assumes a common point — acceptable when both
  legs quote the same instrument at the same price scale, but worth noting for
  mixed 2dp/3dp venues (there the combined-gap exit still worked because it
  compares Px directly).
- **Risk order-spacing** (`risk_limits.json` 120 s) throttles repeat entries
  after a cycle; expected, not an error. Use `risk_limits.json` to tune.
- **Port override**: the desktop `connections.json` store overrides
  feeder/executor ports; CLI `--mtN-profile-a/b` (loaded after the store) wins —
  use `=`-form flags, and quote profile names that contain spaces.

## Verdict

**All 4 scenarios executed a full OPEN→FILLED→CLOSE round trip on live demo
accounts, all flat afterwards (AUDIT 0 positions on 21003/21004/21005/21006).**
Scenario 3 required assigning two distinct MT4 accounts; the engine's
two-distinct-accounts guard first refused the same-account attempt (correct
fail-closed behavior), then the pair traded cleanly once MT4-B was set to
ICMarketsSC-Demo04 44980411. Execution across MT4, MT5, and cross-platform
MT5↔MT4 is proven with per-venue native symbol names and per-leg digit scales.
