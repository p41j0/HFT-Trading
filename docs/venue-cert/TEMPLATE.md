# Venue certification record

One file per venue that is being promoted from `template`/`catalogued` to
`native`. Copy this template to `docs/venue-cert/<venue>.md`, fill it as each
stage runs, and only flip the Connectors (S25) label after every gate passes.

The runbook that defines these stages lives in `docs/usage.md` §"Runbook
sertifikasi venue non-native". This file adds the evidence record that was
missing: what was actually run, on which account, with what output.

Rules that apply to every stage:

- Demo account only until the final promotion decision. No live credentials in
  this file, in the repo, or in a shell history.
- Credentials come from a named environment variable; record only the variable
  NAME and whether it was present.
- A stage fails closed: no output file, no gate pass, no promotion.
- Do not record passwords, tokens, account numbers beyond a demo identifier, or
  raw FIX payloads containing 554/925.

---

## Venue

| Field | Value |
|---|---|
| Venue / connector name | |
| S25 row (Connectors page) | |
| Transport | FIX 4.4 / cTrader OpenAPI / REST+WS / other |
| Environment | demo / live |
| Host:port | |
| Demo account reference | |
| Date started | |
| Operator | |

## Stage 1 - adapter exists and unit tests pass

| Check | Command | Result |
|---|---|---|
| Codec unit tests | `build_release/Release/hft_tests.exe` | |
| Adapter registered in S2 | `hft_mvp --check-config <cfg>` prints `provider ... connector=<name>` | |
| Constructor flag documented | `docs/usage.md` config table | |

Gate: unit tests green and the provider row prints the new `connector_type`.

## Stage 2 - transport / TLS

| Check | Command | Result |
|---|---|---|
| TLS handshake + cert validation | `hft_tls_probe <host> <port>` | exit code: |
| Output line | expected `TLS OK ... certificate validated` | |
| Plain port still refused where required | `--check-config` rejects TLS version other than the contracted one | |

Gate: `hft_tls_probe` exit 0 before any credential is used.

## Stage 3 - logon

| Check | Command | Result |
|---|---|---|
| Credential env var | `CFIXAPI_PASSWORD` / `HFTFEED_PASSWORD` (present / missing) | |
| Logon probe | `hft_tls_probe --logon ...` | exit code: |
| Redaction | `fix_log_dir` shows 554/925 as `***` | |
| No plaintext fallback | handshake stays TLS when the password is wrong | |

Gate: `LOGON OK` (exit 0). A failed logon must not silently retry over plain
TCP.

## Stage 4 - quotes

| Check | Command | Result |
|---|---|---|
| Engine started with entries disabled | `min_gap_points` above any plausible gap | |
| Quote counter grows | `fixsession: quote flow 35=W count=...` | |
| Provider summary | `summary_feed.csv` has paired samples | |
| UI status | FAST/SLOW show FRESH (not STALE/NEVER) | |

Gate: quote flow advances and the S20 summary records provider pairs.

## Stage 5 - order + fill + Trades Discovery

| Check | Command | Result |
|---|---|---|
| One entry -> close on demo | `ORDER` -> `REPORT FILLED` -> close `FILLED` | |
| Order journal hash chain | `state/orders.journal` grew, hash chain intact | |
| Trade CSV | `summary_trades.csv` has 13 columns | |
| Orders-vs-journal parity | 1:1 timestamps and exit price | |
| PROTECT outcome | `PROTECTED` or documented `PROTECTFAIL` | |

Gate: a full cycle with parity, or a written explanation for any deviation
(the 2026-12-02 stacked-position note is the precedent).

## Stage 6 - promotion

| Check | Result |
|---|---|
| Stages 1-5 all passed | |
| S25 label changed `template` -> `native` | |
| `docs/usage.md` status line updated with date + account type | |
| Residual risks recorded below | |

## Residual risks

List what remains untested, with the reason (weekend, market closed, broker
limitation, API gap). "Untested" is an acceptable entry; "assumed working" is
not.
