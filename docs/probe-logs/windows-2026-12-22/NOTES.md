# Windows probe run, 2026-12-22

Build: `probe-tools` at d6bbe77 with `DS_PROBES=ON`, Windows 11, GOG 1.11.1
data, single player (`fullscreen=false`, no `zonematch`). About 85 s from
start to exit; the game was quit normally (`ExitProcess(0)`), no crash.

- `probe.txt`: probe.log as written.
- `host.txt`: the host's stdout and stderr (the local path blanked).

The player's own feedback on this run is not recorded yet. Everything below
is read from the log only.

## What the log shows (line numbers in probe.txt)

- **Melee works end to end.** `DamageGoMelee` ran 10 times (from line 909).
  17 hits were requested, processed and reach-checked, 16 passed on to
  `CanHit`. `RequestProcessHitEngaged` arrives from sub_00451964.
- **Characters go down.** `SetLifeState` 1 -> 3 at lines 913, 938, 1091, 1344,
  1371 and 1466, always from sub_00531653. No state above 3 was seen.
- **Melee damage inputs** (`CalculateDamage` from sub_005A8DCA), for example
  min 4.7 max 9.4 against defense 5.16667, and min 1 max 1.5 against
  defense 9.108. `magic` is 0 in all of them.
- **Fire effect damage runs every frame**: effect volume damage has
  min = max = 0.001 and time scale 3.5. In the entries checked, `scale` is
  scaled step / 3.5 (0.0583418 / 3.5 = 0.0166691); it is 0 on the first one.
- **Animation events seen by AnimEventBitTest** (last full report): 1:728,
  9:8, 12:42, 13:1, 16:1.
- **Chores started** (last full report): 0:139 1:26 2:10 3:6 4:3 5:4 6:1 8:4
  11:1 19:1.
- **RPC**: the only route sent without running here is sub_0054263D to -2.
- **Life states read** at the end: 0:16116, 1:108771, 3:4468, no others.
- **Time steps** in the last two reports: frame real delta 0.0167 to 0.0623 s.
  WorldTime step, WorldFx delta and frame delta match each other; their
  minimum is 0.

## Reading it against a Mac log

- Object addresses differ between runs; compare order, counts, callers (sub_)
  and values instead.
- Most kinds log only their first calls (`first(...)` in probe.c) and count
  the rest, so a missing late line is not a missing call: use the `(+n)`
  counts in the `world time` lines.
- World time runs to 44 and is next reported at 143, so the session is not
  one continuous stretch of play.
