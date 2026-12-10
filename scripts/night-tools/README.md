# Helpers of the 2026-11-17 night run

Small wrappers around the project's scripts, as they were used from a
scratch directory (run them from anywhere; they `cd` into the checkout).

- `build.sh`: `sync-tree.sh` + `remote-build.sh`, waits, prints `BUILD-OK`
  or the first errors and exits 1 (a failed build once went unnoticed and
  the old image was flashed again).
- `flash.sh <name>`: fetch + checksum + rescue + `KEEP_DATA=1` flash of the
  last build, waits for the boot, takes a wake lock (`claude-d`) and keeps
  the screen on. Unlocking is a separate helper that is not kept here.
- `ui.sh`: the texts and bounds on the phone's screen (uiautomator).
- `susp.sh [seconds]` (runs on the phone, `/data/local/tmp`): screen off
  without the wake lock for that long, then awake again; `susp.log` has
  the time asleep (kernel clock against wall clock), `ws.a` / `ws.b` the
  wake-up sources before and after.
