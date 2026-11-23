# Co-location & VPS notes (roadmap #8 — operational)

Latency budget for the OneLeg/TwoLeg setups (measured on demo, 2026-11-21/23):

| Path | Observed | Notes |
|---|---|---|
| Feed latency (exchange ts → process) | ~80–500 ms | Dominated by provider/broker network, not code |
| Strategy decision (CPU) | microseconds | Single-thread hot loop, fixed-point math |
| MT5 EA bridge (loopback TCP) | sub-millisecond | Plain local socket, one command per line |
| Broker order RTT from Indonesia PC | Quo ≈ 195–230 ms; IC Markets ≈ 507–540 ms | From broker journals |
| Same brokers on their MT5 VPS | Quo LDN ≈ 12.5 ms; ICM NY ≈ 7.7 ms | From MT5 journal suggestions |

**Conclusion: broker RTT dominates.** Software placement matters far less than
proximity to the broker matching engine for the MT5 legs.

## Recommended deployment

1. Enable the broker's own MT5 VPS for each terminal (Quo London, IC Markets
   New York) — lowest effort, 10–40× RTT reduction.
2. If hosting the engine yourself: pick a VPS near the brokers (LD4/NY4) and
   run the engine + terminals on the SAME machine (EA bridge is loopback).
3. Keep the fast feed (cFIX/hftfeed) on the lowest-latency path available;
   hftfeed colocated in Equinix LD4 (~80 µs routed-to-sent) is the intended
   production fast leg once the trial is approved.

## Measurement procedure (repeatable)

- After each change, record in the engine log: `feed latency avg/max`
  (session stats) and the broker journals' order timestamps.
- Acceptance: MT5-leg median RTT < 15 ms (broker VPS); fast-feed latency
  < 100 ms to the engine.
- Keep terminals time-synced (Windows time service); compare journal times
  in UTC.

## Not implemented in code (by design)

Zero-copy bare-metal (DPDK + hardware timestamping) remains a Linux roadmap
item; current Windows deployments rely on kernel UDP/TCP with the EA bridge.
See README roadmap items #9/#15.