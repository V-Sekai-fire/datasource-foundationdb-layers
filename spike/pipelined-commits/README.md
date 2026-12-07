# Spike: where a 4-island netphysd tick goes

The 256-cube ground scene (4 islands of 64, guest ebfc43f with sleep on, every cube at rest) runs at about 14–27
ticks/s on one node against a 64 Hz target (15.6 ms per turn). The cause is the per-island time below.
netphysd at a8cf542c1 logs each island's per-tick time, averaged over 64 ticks, with `NETPHYSD_DEBUG=1`.
The run is off-live, on the desk, under rootful podman with local FDB (ssd).

| per island, per tick | guest step | FDB commit wait | publish |
|---|---|---|---|
| zone 7777 | 2.02 ms | 9.31 ms | 0 |
| zone 7778 | 2.05 ms | 8.99 ms | 0 |
| zone 7779 | 1.99 ms | 9.28 ms | 0 |
| zone 7780 | 1.99 ms | 9.16 ms | 0 |

| schedule | turn | ticks/s |
|---|---|---|
| serial: step, commit, step, commit … (today) | 4 × (2 + 9.3) ≈ 45 ms | ≈ 22 |
| commits in flight together within a turn | Σ steps + last commit ≈ 18 ms | ≈ 55 |
| tick N's commit overlaps tick N+1's steps | max(Σ steps, commit) ≈ 10 ms | 64 (budget 15.6 ms) |

The guest never sets the asleep flag (bit 0) on a resting cube, so netphysd's skip for asleep cubes never fires.
Every tick therefore commits 2 rows per cube, its pose and its Morton pointer, for cubes that did not move. The
next measurement is the commit wait with that flag set.
