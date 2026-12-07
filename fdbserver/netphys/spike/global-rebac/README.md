# Spike: the ReBAC authority on space-wide store rows (step 2b of proximity ownership)

Owner 2026-12-07: "rebac is global". Today `holds` (9), `controls` (4) and `clock` (5) are keyed
`(tag, zone, gid)`, with gids running 1..N inside each island zone, so a cube's authority lives with its island.
This spike splits `rebacApply` into `rebacApplyKeyed(txn, keyOf, …)`, which has the same logic and a key
function. It runs today's per-zone keys against relational-store rows `(space, relation, cube)` (StoreTuple
layer, as StoreCatalog.h rows). The cube id is stable: `birthZone << 32 | gid`, fixed at seed and never
changed by a merge or split.

Run: `c++ -std=c++20 -O2 -I. -Icontrib/fz/src/transport fdbserver/netphys/spike/global-rebac/global_rebac_spike.cpp`,
timed under the desk lock, pinned to core 4, on MemTxn.

| ops | identical outcomes | committed | denied |
|---|---|---|---|
| 20000 | 20000 | 6195 | 13805 |

| after the cube moves from zone 7 to zone 8 | holder's STATE | another player's GRAB |
|---|---|---|
| per-zone keys | DENIED | COMMITTED |
| space-wide rows | COMMITTED | DENIED |

| key | bytes | ns per apply (MemTxn, desk) |
|---|---|---|
| (tag, zone, gid) | 9 | 776 |
| (space, relation, cube) tuple | 15 | 1296 |

RESULT: PASS

Findings:
- Same authority: 20000 random GRAB/TAKE/STATE/RELEASE ops from 4 players over 6 cubes give identical outcomes.
- **Per-zone keys break when a cube changes island.** The holder's STATE is DENIED and another player's GRAB
  steals the cube. Space-wide rows keep the hold: STATE is COMMITTED and the steal is DENIED.
- Cost: 15-byte keys instead of 9; the MemTxn apply cost is dominated by the tuple pack. That is noise next to
  an FDB commit (milliseconds).

Left for the PR (Lean first, then C++):
- `Authority.lean` over `RelationalStore` rows: `schema` rows for holds, controls and clock in the space,
  values as `(version, player)` and `(version, clock)` tuples (the spike still writes raw u32/u64 values).
- Migration: for one deploy read the new rows and fall back to the old keys, then clear the old keys.
