# Sentinel

## Purpose

Sentinel is a lightweight C++ Windows diagnostics agent that continuously records system telemetry so that when my computer lags, WSL crashes, Cursor freezes, etc., I can inspect what happened immediately before the incident.

## How it works

The monitor runs one sampling pass per second. Each pass collects system telemetry and process telemetry, detects anomalies, attaches process context to them, and saves the result to SQLite as one tick. Telemetry history lives only in SQLite; the monitor keeps no in-memory sample history.

### System telemetry

| Piece | Role |
| --- | --- |
| `SystemCollector` | Calls `GetSystemTimes` and `GlobalMemoryStatusEx`, then turns counters into a `SystemSample` |
| `cpu_math` | Converts `FILETIME` to `uint64_t` and computes CPU % from idle/kernel/user deltas (kernel time includes idle) |

The first collection is a CPU baseline and produces no sample. A Win32 failure is reported through monitoring health and does not stop monitoring. Each Win32 read sequence and CPU-baseline update stays under one lock across concurrent callers.

**Metrics:** UTC timestamp, CPU usage over the previous interval, physical memory used, and physical memory available.

### Anomaly detection

| Signal | Detail |
| --- | --- |
| High CPU | Starts an episode after three consecutive samples at or above 90%; stops it after three consecutive samples below 90% |
| High memory | Applies the same confirmation rules to `used / (used + available)` memory percentage |
| Sampling delay | Emits an event when consecutive samples on an awake machine are more than 1.5 seconds apart |

Detection uses `std::chrono::steady_clock`, so elapsed-time and delay detection are not affected by wall-clock changes. Resource events carry `Started` or `Stopped` state; sampling delays carry `Occurred` state. `AnomalyDetector` uses system telemetry only.

Sleep and hibernation are never a sampling delay. The owner subscribes to Windows suspend and resume notifications without a window. Once Windows announces a suspend, the owner runs no further sampling pass until the machine resumes. On resume, the detector forgets its previous sample time, so the first pass after resume cannot raise a sampling delay, while a late pass on an awake machine still does. A resume counts even when its suspend notification was missed. A pass that a suspend or resume arrives during may span the sleep, so it is discarded unsaved and the next pass acts on the notification. If no resume arrives within one minute of awake time after a suspend (time asleep does not count), sampling continues as though the machine had resumed and the owner reports a `power` failure diagnostic (`await resume`), so a lost resume never stops monitoring. A suspension is recorded only as a `Suspension` monitoring gap: it is never an anomaly event, leaves anomaly episodes in progress unchanged, and does not start a new monitoring generation. If Windows refuses the subscription, the owner reports a `power` failure diagnostic and keeps monitoring, and a sleep then reads as a sampling delay.

### Process telemetry

`ProcessCollector` reads the system process list once per pass with `NtQuerySystemInformation(SystemProcessInformation)` and records every process's executable name, PID plus creation time, CPU usage, working-set bytes, and private committed bytes. The list covers protected and elevated processes, including the WSL virtual machine host, without administrator rights or opening any process (see ADR 0004). The idle process is not recorded. A failed list read is reported as a process collection failure with its error code; a malformed entry is counted as skipped. PID plus creation time distinguishes a new process from a reused PID. The first sighting of each process establishes a CPU baseline; memory is available immediately.

Process CPU percentage is the change in its kernel-plus-user time divided by the change in machine-wide CPU time. This keeps process percentages on the same 0–100% scale as system CPU. A zero or backward system-time delta, a backward process-time delta, or a missing baseline makes CPU unavailable rather than 0%.

In monitoring status, the process source's `isBaseline` and `hasCpuBaseline` describe the source, not individual processes. The first successful read of a monitoring generation reports `isBaseline: true` and `hasCpuBaseline: false`; every later successful read in that generation reports `isBaseline: false` and `hasCpuBaseline: true`, even when some or all processes have no CPU figure on that pass. A failed read reports both as false and leaves any established baseline in place. To see how much of a process group's CPU was measured, compare its `measuredProcessCount` with its `processCount`.

The aggregator combines `Cursor.exe` processes into **Cursor** and `vmmemWSL` or `vmmem` (with or without `.exe`) into **WSL**. Other processes are grouped by executable name. It sums working-set bytes and private committed bytes over every member. Group CPU is the clamped sum over the members that had a CPU measurement on that pass, and each group reports its member count and measured-member count, so a new helper process lowers the measured count instead of blanking the group's CPU. Group CPU is unavailable only when no member was measured. History saved before measured-member counts existed reports that count as unknown. Working set is resident memory and may include shared pages, so summed group memory is an estimate rather than exclusive RAM ownership. WSL here refers to its Windows VM host process, not individual Linux processes.

Each pass keeps the top 10 groups by CPU and the top 10 by working set. It also keeps every [tracked process group](#settings) that is running, however quiet.

### Attribution

When the system detector emits an event, an attribution step attaches the selected process groups from the same sampling pass. The event keeps both the detector's episode timestamp and the system/process capture times. If process collection failed on that pass, the event has no process context.

System and process samples include a UTC timestamp for persistence while keeping monotonic timestamps for elapsed-time calculations.

## Persistence

The monitor writes each available system sample, the selected process groups, and every anomaly event with its captured process-group context to SQLite in one transaction per tick. Selection keeps the top 10 by CPU, the top 10 by working set, and any tracked process groups, with duplicates stored once. New ticks do not store per-PID process rows. Events keep both the original episode timestamp and the later observation timestamp. The owner's database uses write-ahead logging with normal synchronisation: readers never block its saves, and a power loss can lose roughly the last second of telemetry but cannot corrupt history. Anomalies are stored apart from their tick's row, so removing only that row keeps them until retention expires them: after 30 days an anomaly goes with its tick, while the size cap takes the tick alone. Existing databases convert on the owner's next start. Stored event types and states have fixed integer values. The database records its format version, and Sentinel refuses to open one written in a newer format than it understands.

The database also records **monitoring gaps**: intervals in which the owner saved no ticks, with their cause, so missing ticks are explained rather than silent:

| Cause | Recorded when | Interval |
| --- | --- | --- |
| `Recovery` | The first new tick saves after a persistence failure, in the same transaction | From the last tick saved before the failure to that new tick |
| `Suspension` | The first new tick saves after the machine resumes from sleep or hibernation, in the same transaction | From the last tick saved before the suspension to that new tick |
| `OwnerStopped` | An owner starts after the previous owner recorded a clean stop (`sentinel stop`; Ctrl+C, Ctrl+Break, or closing the console window of a foreground owner; or, with a background owner, signing out, restarting, shutting down, or a request to close it) | From the last saved tick to the new owner's start |
| `OwnerInterrupted` | An owner starts after the previous owner ended without a clean stop | From the last saved tick to the new owner's start |

When the owner was also recovering when the machine slept, that one gap is `Suspension`: recovery accounts for seconds at most. Gaps never overlap: a gap starts no earlier than the end of the latest one, so after an owner that saved no tick, the next owner's gap starts where the previous gap ended, and a gap that would cover no time is not recorded. Sentinel never guesses whether an interruption was a crash, power loss, logoff, or Windows shutdown. Gaps are not backfilled: gap tracking begins when an owner of this version first starts on a database, and that time is reported as `recordedSince`. Gap causes are stored as fixed integers; a stored cause this version does not know makes the `gaps` query `Unavailable` rather than being reported as another cause. The permanent project archive uses compact JSONL, with one anomaly or sample per line and a manifest describing the project.

## Repository layout

- `engine/include/sentinel/`: public C++ headers, included as `sentinel/...`.
- `engine/src/`: telemetry collectors, detection, attribution, storage, and Windows data paths.
- `engine/tests/`: engine unit and integration tests.
- `apps/cli/`: the `sentinel` command-line executable.
- `apps/launch/`: the library that starts the background owner and manages autostart.
- `apps/desktop-helper/`: `sentinel-desktop-helper`, through which the planned desktop app reaches Sentinel, and its tests.
- `apps/background/`: `sentinel-background`, the monitoring owner without a console or a visible window.
- `integrations/mcp/`: the `sentinel-mcp` MCP adapter (the `sentinel_mcp` server library and a thin
  `main`) and its tests.
- `cmake/`: the default install folder and the script that `cmake --install` runs.
- `.github/`: the check that builds Sentinel and runs the tests on every pull request.
- `docs/`: architecture decisions (`docs/adr/`), the desktop UI design (`docs/design/`), specs, and agent guidance.

The root CMake project coordinates the engine, the CLI, and the MCP adapter. The engine builds as
`sentinel_engine`; `sentinel_telemetry` remains a CMake alias. The shared client
builds as `sentinel_client` without SQLite or collector dependencies. Both use
`sentinel_text` (`sentinel/text_encoding.h`) for UTF-8/UTF-16 conversion. `sentinel_owner_host`
(`sentinel/monitoring/owner_host.h`) runs the owner over both; the CLI and `sentinel-background` link it. `sentinel_launch`
(`apps/launch/`) starts `sentinel-background` and manages autostart, and links only `sentinel_client`. The MCP adapter
links only `sentinel_client` (ADR 0005), and the desktop helper only `sentinel_client`, `sentinel_launch`, and `sentinel_production_locations` (ADR 0008).
Executables are written to the root of the build directory. The planned desktop GUI will live
in `apps/desktop/` when implemented.

## Build

Toolchain: Visual Studio 2026 Build Tools (`cl`), CMake, Ninja, Windows SDK. Run these from an x64 Developer Command Prompt so `cl` is on `PATH` (MSYS `g++` must not win).

To run Sentinel, build Release:

```bat
cmake --preset windows-msvc-ninja-release
cmake --build --preset windows-msvc-ninja-release
```

Binaries: `build-release/sentinel.exe`, `build-release/sentinel-background.exe`, which must stay in the same folder as it, the MCP adapter `build-release/sentinel-mcp.exe`, and the [desktop helper](#desktop-helper) `build-release/sentinel-desktop-helper.exe`, which also needs `sentinel-background.exe` beside it.

For development, build Debug, which goes to `build/`:

```bat
cmake --preset windows-msvc-ninja
cmake --build --preset windows-msvc-ninja
```

Run the monitoring owner from the Release build: a Debug owner answers history queries many times slower, so long ranges run past their time limit.

The build fetches pinned SQLite 3.46.1 and nlohmann/json 3.11.3 sources. Network access is needed for the first configure unless CMake's dependency cache is populated.

## Install and upgrade

Install the Release build into a permanent folder, so that rebuilding or deleting a build directory never
affects monitoring:

```bat
cmake --install build-release
```

This puts `sentinel.exe`, `sentinel-background.exe`, `sentinel-desktop-helper.exe`, and `sentinel-mcp.exe`, and nothing else, in
`%LOCALAPPDATA%\Programs\Sentinel`, without administrator rights. For another folder, add
`--prefix "D:\Tools\Sentinel"`, or configure with `-DCMAKE_INSTALL_PREFIX="D:/Tools/Sentinel"` to make it
that build directory's own default.

To upgrade, build Release again, then:

```bat
%LOCALAPPDATA%\Programs\Sentinel\sentinel.exe stop
cmake --install build-release
%LOCALAPPDATA%\Programs\Sentinel\sentinel.exe start --background
```

While a monitoring owner is running, or when that cannot be determined, the install fails without changing
anything. Start one again only after the install has finished. MCP clients can stay connected: an executable
that is in use is renamed to `<name>.old-<timestamp>` and the new one takes its place. Connected clients keep
the old adapter until they reconnect. A later install deletes the old copies that are no longer in use. If an
install fails partway, the earlier executables are put back.

## Use

These commands use the Release build; with an installed Sentinel, run
`%LOCALAPPDATA%\Programs\Sentinel\sentinel.exe` instead of `build-release\sentinel.exe`.

Start monitoring, check it, and stop it:

```bat
build-release\sentinel.exe start --background
build-release\sentinel.exe status
build-release\sentinel.exe stop
```

`start --background` runs the owner with no window, so the terminal can be closed. `start` alone runs
it in the terminal, until that is closed. To have monitoring start whenever you sign in to Windows, see
[Autostart](#autostart). Other commands:

```bat
build-release\sentinel.exe start
build-release\sentinel.exe autostart status
build-release\sentinel.exe query status
build-release\sentinel.exe query anomalies --params "{\"from\":1790000000000,\"to\":1790003600000,\"types\":[\"HighCpu\"],\"groups\":[\"cursor.exe\"],\"limit\":5}"
build-release\sentinel.exe query systemSeries --params "{\"from\":1790000000000,\"to\":1790086400000,\"bucket\":300000}"
build-release\sentinel.exe query processGroupSeries --params "{\"from\":1790000000000,\"to\":1790003600000,\"bucket\":60000,\"groups\":[\"cursor.exe\",\"wsl\"]}"
build-release\sentinel.exe query topProcessGroups --params "{\"from\":1790000000000,\"to\":1790003600000,\"metric\":\"Cpu\",\"limit\":10}"
build-release\sentinel.exe query gaps --params "{\"from\":1790000000000,\"to\":1790086400000}"
build-release\sentinel.exe start --background --max-db-size-mib 4096
build-release\sentinel.exe archive create cursor-investigation --name "Cursor lag investigation"
build-release\sentinel.exe archive add cursor-investigation --from 2026-09-24T18:00:00Z --to 2026-09-24T19:00:00Z --app cursor.exe --events cpu,memory,collection-lag --include-samples
```

Sentinel stores runtime data under `%LOCALAPPDATA%\Sentinel\`, using Windows known folders rather than an environment variable lookup. `sentinel.db` holds system samples, selected process groups, and anomaly events, with [older ticks packed](#older-history), `settings.json` holds the saved [settings](#settings), and `diagnostics.log` holds monitoring diagnostics. Existing per-PID rows from older versions remain readable. Records older than 30 days are removed at startup and then hourly while the owner runs. A gap that ended before that time is removed, one spanning it keeps only its later part, and `recordedSince` advances to it. A 2 GiB default database cap may remove single ticks sooner, but [not what is kept for 30 days](#what-is-kept-for-30-days). The cap covers `sentinel.db` itself; its write-ahead log, `sentinel.db-wal`, is kept to about 4 MiB beyond it. A retention failure while operating is reported as a diagnostic and retried an hour later without interrupting monitoring. The database size limit can be changed in the [settings](#settings), or with `--max-db-size-mib` for one monitoring run. Persistence failures pause collection and trigger up to three engine recovery attempts after 1, 2, and 4 seconds. The budget replenishes after 60 seconds of successful persistence. Exhaustion leaves the owner reachable in `Failed` until it is stopped, with `sentinel stop`, or Ctrl+C for a foreground owner, and started again.

### What is kept for 30 days

| Kept for 30 days | Deleted sooner when `sentinel.db` reaches its size limit |
| --- | --- |
| Monitoring gaps, and since when they are recorded | Never |
| Anomalies, with the process groups captured with them | Only when nothing else is left to delete but the latest tick |
| [History summaries](#history-summaries): statistics of each 5 minutes | Once only the latest tick is left, oldest first |
| Ticks: the system and the process groups, once per sampling pass | First, oldest first. The latest one always stays |

Everything kept counts towards the limit, and the limit holds. Before ticks are deleted to save space, they are
summarized, so a week or a month still has its CPU, memory, rankings and anomalies, and only its detail is gone:

- **Ranges longer and shorter than 24 hours** both use the summaries of deleted ticks, for buckets that hold whole
  5-minute stretches. `detailDeleted` in the answer [says where](#how-history-is-kept).
- **An episode** whose ticks are gone keeps its start, end and captured process groups, and has no `peak`. When only some of
  its ticks are gone, `peak` is that of the others and says so with `isPartial`.
- **`archive add`** still copies such an anomaly, with `system` null, as that was its tick's. It copies no sample of a deleted tick.
- **A failure to delete** between sampling passes is reported as `persistence` / `shrinking`, the same one at most once a
  day, and tried again.
- **Lowering the limit** does not hold up monitoring: the owner deletes a little after each save and between sampling
  passes, and the file stays larger until it is done.
- **Ticks that cannot be summarized** because of a failure are not deleted, and the file stays a little over the limit, unless a save
  finds the database full. Saving comes first. A `summarizing` failure is then reported, the same one at most once a day.

### Older history

While the owner runs, it packs ticks older than an hour into losslessly compressed blocks of up to 5 minutes each. Nothing
is lost: history queries, the MCP tools and `archive add` give the same answers from packed ticks, and anomalies keep the
process groups captured with them. [ADR 0009](docs/adr/0009-lossless-compression-of-older-history.md) gives the reasons.

- **How much fits:** a packed tick takes about 130 bytes instead of about 1.4 KB, and its share of a
  [history summary](#history-summaries) about 20 more, so 30 days of continuous recording take roughly 400 MB. The default 2 GiB cap leaves ample room for them; unpacked, it held about 17 days.
- **History from before the upgrade** is packed too, oldest first, at about one block a second. For 30 days that comes to about
  two and a half hours, calculated from the number of blocks and the rate observed over the first half, not measured to the
  end, so rare worst cases over the full conversion were not observed at real pace. An owner that stops partway goes on at
  its next start. Ticks with per-process rows from old versions stay as they are.
- **Packing gives way** to sampling passes, saves and a stop. The space it frees goes back to the file, also when the database
  has reached its size cap, and no tick is deleted to make room for packing.
  On a disk too slow to pack 5 minutes in the time between two passes, it packs fewer ticks at a time, at least about
  9 seconds of them, and then longer runs again. Such short blocks take more space, and stay as they are.
  Moving what was written from the write-ahead log into the database cannot be cut short. Packing does so often, to keep
  it quick, but on a very slow disk it can still cause a sampling delay.
- **A failure** leaves the ticks as they were and is reported in the diagnostics as `persistence` / `packing`, the same one
  at most once a day. Packing goes on with newer ticks, and tries those that failed again after an hour, once it has
  packed the newer ones. Monitoring continues. A full disk is such a failure; a database at its size cap is not.

> **Older versions of Sentinel do not see packed history, and give no warning.** An owner or `archive add` from before this
> version reads the same database as if everything older than about an hour were missing. Use one version for
> both, and do not go back to an older one. The packed history is still there when you return to this version.

#### History summaries

With each block, the owner saves the statistics of its ticks, a history summary of the system and of every process
group in each 5 minutes: counts, sums, minimums, maximums and lowest member coverage. It outlives the ticks when these are
deleted to save space. `systemSeries`,
`processGroupSeries` and `topProcessGroups` use summaries for ranges longer than 24 hours, so 7 and 30 days stay well
within the 2-second time limit. The answers are the same as from the ticks, except that averages and sums can differ by
rounding.

- **Ticks are still read** where a summary does not fit: the ends of a range, the most recent hour, ticks that could not be
  packed, and history that is not summarized yet.
- **History packed by a version without summaries** is summarized by the owner by itself, oldest first, one block between two
  sampling passes, after all older ticks are packed. It gives way as packing does, and goes on at the next start.
  At about one block a second, 30 days take about two and a half hours. That is calculated from the number of blocks and
  the rate observed over two minutes, not measured to the end. Until it is done, `beingSummarized`
  [says where](#how-history-is-kept) answers still come from ticks.
- **Ticks with per-process rows from old versions are not summarized** unless they are deleted to save space. They are never
  packed, as a block cannot hold those rows, and a summary of ticks that are still there belongs to a block. A
  long range over them stays slow and can run past the time limit, without `beingSummarized` or the `Timeout` error saying why,
  until they are 30 days old and deleted.
- **A series uses summaries only when its buckets line up with them:** `from` and `bucket` must be multiples of 5 minutes
  (300,000 ms). Otherwise it reads ticks, which takes longer and can run past the time limit over 30 days.
- **Saving them** is part of packing, so a block and its summaries are saved or fail together, and a failure is reported as
  described above. Deleting old ticks can cut a block, whose rest is then summarized again. If that fails after 30 days, the ticks are
  still deleted, queries read the rest from its ticks, and a `summarizing` failure is reported, the same one at most once a day.
  The owner tries again after an hour.

`archive create` makes a permanent project folder under the Windows Documents known folder at `Sentinel\investigations\`. `archive add` copies records from the half-open UTC range `[from, to)` into `anomalies.jsonl` and, when requested, `samples.jsonl`. Repeating the same selection does not duplicate records. Application names match case-insensitively. An anomaly record contains its captured process groups, while a sample record contains the selected process groups for that tick. An application filter selects matching groups; known executable names such as `cursor.exe` also match their group names. System samples remain in the chosen range. The manifest records project metadata, contents, and committed file lengths so an interrupted append can be repaired on the next add. `archive add` opens the database read-only, without migrating, vacuuming, or writing it, so it works with or without a running owner and never delays the owner's saves. It may leave SQLite's empty `sentinel.db-wal` and `sentinel.db-shm` side files, which the next owner reuses. If an older version of Sentinel was interrupted mid-save, `archive add` asks you to start Sentinel once so the owner can roll that save back. Archives are not pruned with SQLite. Automatic archive rules and generated project READMEs are future work.

See [engine/tests/README.md](engine/tests/README.md) for how tests are organized and how to run them.

## Shared monitoring owner and client

One owner monitors for the current Windows user, in the background or in a terminal. A second
owner is rejected, and closing a status client does not stop monitoring.

`sentinel start --background` runs the `sentinel-background.exe` beside `sentinel.exe`, with no
window and independent of the terminal. It succeeds only once the new owner answers `status`. It
prints the reason and exits with 1 when an owner is already running, `sentinel-background.exe` is
missing, the owner cannot start, or the owner has not answered after 10 seconds. In that last case
the owner is left alone and may still start. A few terminals and tools end everything started from
them and allow no exception; an owner started there ends with them. The command still succeeds there,
and prints a warning when it can tell: Windows does not reveal every such case.

`sentinel start` runs the owner in the terminal instead, until it is stopped or the terminal
closes. Both use the saved database size limit, or the default of 2048 MiB when none is saved (see
[Settings](#settings)). With `--max-db-size-mib`, either uses that limit for that run instead, and leaves the
saved one as it is.

A cooperative stop also works during recovery backoff. It is recorded in diagnostics and, as a
clean stop, in the database, so the next owner reports the downtime as an `OwnerStopped` gap. An
owner that ends without one leaves an `OwnerInterrupted` gap:

| What happens | Background owner | `sentinel start` in a terminal |
| --- | --- | --- |
| `sentinel stop` | `OwnerStopped` | `OwnerStopped` |
| Ctrl+C or Ctrl+Break in the terminal, or closing it | Keeps running | `OwnerStopped` |
| Signing out, restarting, or shutting down | `OwnerStopped` | `OwnerInterrupted` |
| A crash, a power loss, or being ended by force | `OwnerInterrupted` | `OwnerInterrupted` |

A request to close a background owner, such as `taskkill` without `/F`, is also a clean stop.

Windows allows only a few seconds when a session ends or a console window closes. If it ends the
owner before the stop is saved, the gap is `OwnerInterrupted`. After a console window closes, the
owner waits at most 3 seconds for the monitoring worker to stop. Unless
[autostart](#autostart) is on, nothing starts the owner again at the next sign-in; run
`sentinel start --background` again.

`sentinel stop`, from any terminal of the same user, stops the running owner wherever it was
started and whatever its state, including `Recovering` and `Failed`. It returns once the owner
process has exited, so its executable can be replaced, including when that owner was already
stopping and no longer answers. Exit codes:

| Code | Meaning |
| --- | --- |
| 0 | The owner stopped and its process has exited, or no owner was running. |
| 1 | The owner had not exited after 10 seconds, or it could not be asked to stop. The reason is printed. |

It never ends the owner by force, which could cut off a save. An owner from a version without
`stop` cannot be asked, so the command says to press Ctrl+C in that owner's console.

Clients talk to the owner through a local named pipe restricted to the same user.
Each connection carries one length-prefixed JSON request
`{"protocol": 2, "method": ..., "params": {...}}` and one length-prefixed JSON
response holding either `result` or `error: {kind, message}`. Error kinds are
`UnknownMethod`, `InvalidParams`, `Unavailable` (with a `reason`), and `TooLarge`.
A request that is not a JSON object, has a protocol number other than 2 (including
a protocol 1 request), has no `method` string, or has `params` that are neither an
object nor `null` gets `InvalidParams`. Requests are capped at 64 KiB and responses at 4 MiB;
either limit gives `TooLarge`. Fields and error kinds may be added without changing
the protocol number, and clients ignore fields they do not know; only a breaking
change bumps it. Every enumerated value is sent as its name. Protocol 1 is no
longer served.

`sentinel query METHOD [--params JSON]` sends one request and prints the raw
response envelope. Exit codes:

| Code | Meaning |
| --- | --- |
| 0 | The owner returned a `result`. |
| 2 | The owner refused the request with a typed `error`. |
| 1 | The owner is unreachable, the transport failed, the command line is invalid (including `--params` that is not JSON), or a limit was saved that one in the sign-in entry still overrides (see [Settings](#settings)). |

`sentinel status` is the shortcut for `sentinel query status` and uses the same exit
codes. It now prints the full protocol 2 envelope `{"protocol": 2, "result": {...}}`
rather than the bare status object, so scripts read the status under `result`.
The `status` result includes current health, bounded
recent diagnostics, the latest saved sampling pass (or `snapshot: null` during
startup), and `episodesInProgress`: each anomaly episode whose start has been saved
and whose stop has not, with its type, start time, and value at start. The list is
empty after recovery begins a new monitoring generation, because an episode never
spans two generations, and while the owner is `Failed`. System and process sources are optional independently;
older process values are never substituted. Owner identity, monitoring generation,
sequence, and UTC timestamps distinguish repeated snapshots, stale evidence,
recovery, and whole-owner restarts. Monotonic collector timestamps stay within the
owner and are not transmitted.

The `stop` method takes no parameters and answers with an empty `result`; the owner begins to
stop only after answering. It was added without changing the protocol number, so an older owner
answers `UnknownMethod`. `sentinel stop` is its client. The MCP adapter and the desktop helper offer no way to call it.

### Settings

The owner keeps two settings in `%LOCALAPPDATA%\Sentinel\settings.json`, which only it writes:

- **Database size limit:** how large `sentinel.db` may grow before the oldest ticks go, and only then
  [what is otherwise kept for 30 days](#what-is-kept-for-30-days). A change applies when the owner next starts.
- **Tracked process groups:** up to 20 process groups that every tick saves while they are running, however
  quiet they are. A change applies from the next sampling pass, without a restart.

Four owner methods read and change them, each answered with the settings as they then are:

| Method | Parameters | What it does |
| --- | --- | --- |
| `settings` | none | Changes nothing. |
| `setMaxDatabaseSize` | `maxDatabaseSizeMiB`: a whole number of mebibytes, at least 1 | Saves the limit. |
| `trackProcessGroup` | `name`: a process group, such as `notepad.exe` | Tracks the group. |
| `untrackProcessGroup` | `name` | Stops tracking it. History already saved stays. |

```bat
build-release\sentinel.exe query settings
build-release\sentinel.exe query setMaxDatabaseSize --params "{\"maxDatabaseSizeMiB\":4096}"
build-release\sentinel.exe query trackProcessGroup --params "{\"name\":\"notepad.exe\"}"
```

```json
{"maxDatabaseSizeMiB": {"saved": 4096, "inUse": 2048, "default": 2048}, "trackedProcessGroups": ["notepad.exe"]}
```

`saved` is `null` until a limit is saved, and an owner then starts with `default`. `inUse` is the limit this
owner keeps to, so a `saved` limit that differs from it needs a restart to apply. They also differ while an
owner runs with a limit from its start command. That limit is never saved. An entry for
[autostart](#autostart) from an earlier version may contain one, which overrides the saved limit at every sign-in.
So `sentinel query setMaxDatabaseSize` removes it once the new limit is saved. If it cannot, it says that the limit
was saved but the entry was not updated, and exits with 1. A change that is refused or fails leaves the entry alone.

Names match as `anomalies` matches them, so `cursor.exe` tracks **Cursor**, and results use canonical names. A
21st group, a group already tracked, an empty name, and untracking a group that is not tracked are
`InvalidParams`, as is a size Sentinel cannot keep to. The settings can be read and changed whatever the
monitoring state, including `Recovering` and `Failed`. Changing them never delays a sampling pass or a save.

A change is answered once it is on disk. If it cannot be saved, the answer is `Unavailable` and nothing
changes. An interrupted change leaves the old settings or the new ones, never a mixture. With no file, the
defaults apply. When the file is damaged, the owner reports that as a `settings` diagnostic and monitors with the
defaults, and the next change replaces the file. When it cannot be read, or a newer version of Sentinel wrote
it, the owner does the same but refuses changes, so that none overwrites settings that may be good.

An owner from before these methods answers `UnknownMethod`. The MCP adapter offers no way to call them: an
agent must not change what Sentinel records.

**History queries.** The owner answers history queries itself; clients never open `sentinel.db` (see
ADR 0003). Each query uses its own read-only connection, separate from collection
and saving, so a query never delays a sampling pass or a save. Every history result
includes `monitoringState`, the owner's current state, so a client can tell when
history may end early. Queries are answered while the owner is `Recovering` or
`Failed` whenever the database can be read. When it cannot be opened or read, the
answer is `Unavailable` with reason `Unreadable`, never an empty list. A query that
runs longer than 2 seconds is `Unavailable` with reason `Timeout`. A result over
4 MiB is `TooLarge`; narrow the range or filters and ask again. A client waits up to
5 seconds for an answer to begin. `from` and `to` must lie within about 29,000
years of 1970 (±922,337,203,685,477 ms, the owner's clock range); a time beyond
that is `InvalidParams`, as is `to` earlier than `from`.

`anomalies` lists the anomalies that occurred in a time range, in pages of up to 200:

| Parameter | Meaning |
| --- | --- |
| `from`, `to` | Required. UTC milliseconds since the Unix epoch; the half-open range `[from, to)` of occurrence times. |
| `types` | Optional. Anomaly types to include: `HighCpu`, `HighMemory`, `SamplingDelay`. |
| `groups` | Optional. Process groups to include: an anomaly matches when it captured any of them. Names match case-insensitively, in any script, and accept known executable aliases, so `cursor.exe` finds **Cursor** and `vmmemWSL` finds **WSL**. Other groups are named by their executable, such as `notepad.exe`. |
| `cursor` | Optional. The `nextCursor` of the previous page. |
| `limit` | Optional. The most anomalies in this page, a whole number from 1 to 200; 200 when absent or null. It may change from page to page. |

Unknown or malformed parameters are `InvalidParams`. The result is
`{monitoringState, anomalies, nextCursor}`. Anomalies are ordered by occurrence
time, and each has `type`, `state` (`Started`, `Stopped`, or `Occurred`), `value`,
`occurredUtcMs`, `observedUtcMs`, and `processContext`: `null` when process
collection failed on that pass, otherwise `sampledUtcMs` and the captured `groups`
in the same shape as status, always under canonical names. `nextCursor` is `null`
on the last page; following it returns every anomaly in the range exactly once,
whatever `limit` each page asks for.

`episodes` lists whole anomaly episodes, and sampling delays, in pages of up to 200. Use it instead of
pairing `Started` and `Stopped` events from `anomalies`:

| Parameter | Meaning |
| --- | --- |
| `from`, `to` | Required. UTC milliseconds since the Unix epoch. An episode is listed when any part of it lies in the half-open range `[from, to)`, and always whole. A sampling delay is listed when it occurred in the range. |
| `types` | Optional. As for `anomalies`. |
| `cursor` | Optional. The `nextCursor` of the previous page. |
| `limit` | Optional. The most episodes in this page, a whole number from 1 to 200; 200 when absent or null. It may change from page to page. |

Unknown or malformed parameters are `InvalidParams`. The result is `{monitoringState, episodes, nextCursor}`.
Episodes are ordered by start, those whose start is no longer saved first. `nextCursor` is `null` on the last page;
following it returns every episode exactly once, whatever `limit` each page asks for. An episode of `HighCpu` or
`HighMemory` has:

- `startUtcMs` and `startState`: `Observed`, or `NotSaved` with a `null` time when the start was deleted as old history.
- `endUtcMs` and `endState`: `Observed`, or with a `null` time `InProgress` while the owner still sees the episode, or
  `NotObserved` when its monitoring generation ended first, because the owner recovered, stopped or was ended.
- `lastHeldUtcMs`: when the end is not `Observed`, the last saved tick on which the episode is known to have held, or `null`
  when that is unknown. It is not the end. An episode without an observed end is in the ranges up to that tick.
- `peak`: `{percent, utcMs, isPartial}`, the highest CPU or memory percentage of its saved ticks and the first tick that had
  it, or `null` when none of them is saved any more. Never zero for lack of data. `isPartial` is `true` when ticks that were,
  or may have been, the episode's are deleted: its true peak may then have been higher, at another time.
- `startProcessContext` and `endProcessContext`: the process groups captured with either event, as `processContext` in
  `anomalies`. `null` when there is no such event or process collection failed.

A `SamplingDelay` is a single moment. It has `occurredUtcMs`, `delayMilliseconds`, the time since the sampling pass
before it, and `processContext`.

An episode goes on across a suspension, but never into another monitoring generation. A recovery while the machine
sleeps leaves no gap of its own. So when the end is `NotObserved`, ticks after a suspension count towards `lastHeldUtcMs`
and `peak` only if three high ones in a row show that the episode went on: a new generation would have started
another. Without them, the episode may have lasted longer, with a higher peak. Only the running owner knows whether an
episode is in progress, and it says so here exactly as in `status`.

An episode's ticks are told by the order they were saved in, not by their times, so an episode whose end was observed is
right also after the system clock was set back. `endUtcMs` and `lastHeldUtcMs` can then be earlier than `startUtcMs`, and a
range that covers only the part of the episode past its `endUtcMs` does not include it. When the end is `NotObserved`, a
recovery after the clock was set back may have left no gap, and then the episode can take in ticks of the next generation.

`systemSeries` summarises system CPU and memory over a time range in buckets:

| Parameter | Meaning |
| --- | --- |
| `from`, `to` | Required. UTC milliseconds since the Unix epoch; the half-open range `[from, to)` of tick times. |
| `bucket` | Required. Bucket length in whole milliseconds, greater than zero. |

Buckets start at `from` and step by `bucket`; the last one ends at `to` and may be
shorter. Over more than 24 hours, choose `from` and `bucket` as multiples of 5 minutes: such a
series is answered much faster, from [history summaries](#history-summaries). When `from` equals
`to` the range is empty and `buckets` is `[]`. A request for more than 1,000 buckets is
`InvalidParams`; choose a larger bucket. The result is
`{monitoringState, buckets, detailDeleted, beingSummarized}`, and every bucket in the range is listed in time order
with `startUtcMs`, `endUtcMs`, `tickCount`, `expectedTickCount`, `cpuUsagePercent`,
and `memoryUsedBytes`. The last two are `{min, avg, max}` over the bucket's ticks
that had a system sample, or `null` when none did, including a bucket with no ticks.
Values are never interpolated.

`expectedTickCount` is `floor((endUtcMs - startUtcMs) / sampleInterval)`, using the
owner's current sampling interval. It is a guide, not a bound: a bucket whose edges
fall between ticks can hold one tick more than expected, and the count is not
reduced for parts of the range in the future or older than retention, which hold
no ticks.

<a id="how-history-is-kept"></a>`systemSeries`, `processGroupSeries` and `topProcessGroups` have two fields that tell a client why a part of the range looks
different. Each is a list of `{startUtcMs, endUtcMs}` in order, within the range, and `[]` when there is none:

- `detailDeleted`: time whose single ticks were [deleted to save space](#what-is-kept-for-30-days). It was recorded, and a summary of
  each 5 minutes is left, unless that had to go too: the time stays listed for 30 days, and its buckets are then empty.
  A bucket includes the summaries that lie wholly in it. One that an edge of a bucket or of the range cuts
  through is in none, as nothing tells which side its ticks were on. So use buckets that are multiples
  of 5 minutes and start at one. Time in a monitoring gap was never recorded and is not listed, also within 5 minutes.
  Nothing tells so precisely of time before `recordedSince`, when gaps were not recorded yet: of that, every whole 5
  minutes with a summary are listed, and none without. Time that the system clock skipped leaves no gap, and may be
  listed once its summaries are gone.
- `beingSummarized`: older time that the owner has not summarized yet, as after an upgrade, in whole 5 minutes. Always `[]` for a range of up to 24
  hours, which does not use summaries. The answer is right, but takes longer, and can run past the time limit. The `Timeout` error
  then says in its `message` that history is still being summarized. Ticks with per-process rows from old versions are not
  listed, as they [are never summarized](#history-summaries) while they are kept.

A tick saves the process groups its sampling pass selected (the busiest by CPU and by
memory, plus tracked process groups), so a group's statistics cover the ticks that saved it.
Group names in both queries below match as `anomalies` matches them, and results
always use canonical names. History saved under any name of a group, such as
`vmmemwsl` for **WSL**, counts as that group.

`processGroupSeries` summarises named process groups over a time range in the same
buckets as `systemSeries`:

| Parameter | Meaning |
| --- | --- |
| `from`, `to`, `bucket` | Required, as for `systemSeries`. |
| `groups` | Required. An array of 1 to 20 process group names. Names that mean one group, such as `cursor.exe` and `Cursor`, answer it once. |

The result is `{monitoringState, groups, detailDeleted, beingSummarized}`, the last two [as above](#how-history-is-kept), with one `{name, buckets}` per requested group in
request order. Each bucket has `startUtcMs`, `endUtcMs`, `expectedTickCount` as in
`systemSeries`, and:

- `tickCount`: the bucket's ticks that saved the group, including passes on which no
  member had a CPU measurement.
- `cpuUsagePercent`: `{min, avg, max}` over the ticks on which at least one member was
  measured, or `null` when none was.
- `workingSetBytes`, `privateBytes`: `{min, avg, max}` over every tick that saved the
  group, or `null` without one.
- `lowestCoverage`: `{measuredProcessCount, processCount}` of the tick with the
  smallest measured share of members, such as 11 of 14. It is `null` when the bucket
  has no tick of the group with at least one member, and also when any of its ticks
  was saved before measured-member counts were recorded, because that coverage is
  unknown.

A group the range never saved is answered with empty buckets. That can mean a wrong name, a
group not busy enough to be saved, or time in which Sentinel saved nothing; it never shows
that the group was quiet. When at least one requested group was saved on no tick in the
range, the result also has:

- `unsavedGroups`: the names of those groups, each once, in request order.
- `savedGroupNames`: the groups the range did save, those saved on the most ticks first,
  ties by name. At most 100.
- `savedGroupCount`: how many groups the range saved, so more than 100 means
  `savedGroupNames` was cut short.

All three are absent when every requested group was saved. When the range saved no group,
or the database predates saved process groups, `savedGroupNames` is `[]` and
`savedGroupCount` is 0.

`topProcessGroups` ranks the process groups saved in a time range:

| Parameter | Meaning |
| --- | --- |
| `from`, `to` | Required. UTC milliseconds since the Unix epoch; the half-open range `[from, to)` of tick times. |
| `metric` | Required. `Cpu` ranks by average CPU over the ticks on which a member was measured; `CpuTime` by the sum of the CPU percentages of those ticks; `Memory` by average working set. |
| `limit` | Required. The most groups to return, from 1 to 100. |

The result is `{monitoringState, expectedTickCount, groups, detailDeleted, beingSummarized}`, the last two
[as above](#how-history-is-kept), with groups highest first, ties by name. `expectedTickCount` covers the whole range. Each group has `name` and the
statistics of a `processGroupSeries` bucket over the whole range. A group that was
never measured ranks last by `Cpu` and `CpuTime`. An average covers only the ticks that saved the
group, so compare `tickCount` with `expectedTickCount`: a group saved on few ticks
may rank high from a brief burst.

Use `CpuTime` for what used the most CPU over a range, and `Cpu` for what was heaviest
while it was active. By `CpuTime`, and only then, each group also has
`cpuPercentOfRange`: its sum divided by `expectedTickCount`. It reads as the group's
average share of the whole machine's CPU over the range, as a lower bound: ticks that did
not save the group, members that were not measured, and time Sentinel saved nothing add
nothing to it. It is `null` for a group that was never measured, and for every group when
`expectedTickCount` is 0, though the ranking still applies. It is not clamped: a range can
hold slightly more ticks than expected, so it can slightly exceed the real share, even 100.

`gaps` lists the monitoring gaps in a time range, in pages of up to 200:

| Parameter | Meaning |
| --- | --- |
| `from`, `to` | Required. UTC milliseconds since the Unix epoch. A gap is listed when any part of it lies in the half-open range `[from, to)`, including one that started earlier. |
| `cursor` | Optional. The `nextCursor` of the previous page. |
| `limit` | Optional. The most gaps in this page, a whole number from 1 to 200; 200 when absent or null. It may change from page to page. |

Unknown or malformed parameters are `InvalidParams`. The result is
`{monitoringState, recordedSince, gaps, nextCursor}`. Gaps are ordered by start time,
and each has `startUtcMs`, `endUtcMs`, and `cause` (`Recovery`, `Suspension`,
`OwnerStopped`, or `OwnerInterrupted`, described under Persistence). `recordedSince` is the UTC
millisecond time gaps have been recorded since: no gap is recorded before it, so
missing ticks earlier than it are unexplained rather than evidence of an idle machine.
After 30 days it moves along with what is kept; deleting ticks to save space does not change it.
It is `null` until an owner of this version has started on the database. `nextCursor`
is `null` on the last page; following it returns every gap in the range exactly once,
whatever `limit` each page asks for.

A `Recovery` gap is recorded only once a new tick saves. When an owner stops, or ends,
while it is `Recovering` or `Failed`, the downtime since its last saved tick is therefore
reported by the next owner as `OwnerStopped` or `OwnerInterrupted`, not as `Recovery`.

C++ consumers link `sentinel_client` and include `sentinel/monitoring/client.h`.
`MonitoringClient::request(method, params)` returns a `Response` with a result or a
typed `ProtocolError`. An error kind this client predates is still typed, as
`ErrorKind::Unrecognized` with the owner's name in `kindName`. `request()` throws
`std::invalid_argument` without connecting when the encoded request exceeds
64 KiB. `read()` is the typed `status` read and throws `RequestError`
if the owner refuses it. `requestAsync()` and `readAsync()` return futures for use
away from a UI thread. `ConnectionError` means transport failed, as `NoOwnerError` when no owner is running, and is never a
typed error; a reachable owner reports monitoring failures through
`MonitoringStatus::health`. `stopOwner(timeout)` asks the owner to stop and waits for its
process to exit; no other operation starts or stops it. The MCP
adapter and the desktop helper below are two such clients.

The engine's reusable `Monitor` owns orchestration, attribution, persistence, and
retention. Replay uses a stable identity saved transactionally with each tick;
commit outcome and post-commit maintenance errors are reported separately.
Existing database history and archive operations remain compatible.
Diagnostics are also written independently of SQLite to
`%LOCALAPPDATA%\Sentinel\diagnostics.log` as JSONL, with at most three 64 KiB files
and 64 recent records in client responses. Logging errors remain visible in health.
Current process coverage counts remain available on every pass; routine exclusion
diagnostics are summarized at most once per minute. Recovery permits one
baseline-only warmup pass per recreated engine, then requires a newly saved pass
or advances through the remaining retry budget.

### Autostart

Autostart is off until you enable it. It starts the background owner whenever you sign in to Windows.
These commands affect only future sign-ins: none starts or stops an owner now, and none needs
administrator rights.

```bat
sentinel autostart enable
sentinel autostart enable --max-db-size-mib 4096
sentinel autostart status
sentinel autostart disable
```

- **Enable:** `enable` registers the `sentinel-background.exe` beside the `sentinel.exe` you run, as the
  value `Sentinel` in your user's `Run` registry key. It fails and changes nothing when that executable is
  missing or the command line would exceed the 260 characters Windows allows.
- **Limit the database size:** with `--max-db-size-mib`, `enable` also asks the running owner to save that limit
  in the [settings](#settings), which applies when an owner next starts, at sign-in or otherwise. The limit is
  not written into the entry. With no owner running, or one too old to save it, the command fails and changes
  nothing: run `sentinel start --background` first. If the limit is saved but Windows then refuses the change to
  the entry, the command says so and fails. Without the option, `enable` needs no owner.
- **An entry from an earlier version** may contain a limit. It keeps working, and overrides the saved one at
  sign-in, until you change the limit with `enable --max-db-size-mib`, `sentinel query setMaxDatabaseSize` or the desktop app. Running `enable`
  without the option keeps it, and says so.
- **Move:** after moving Sentinel, run `enable` again from the new folder; the entry keeps pointing to the old one.
- **Remove:** `disable` removes the entry, and succeeds when there is none.
- **Check:** `status` prints whether autostart is on, the registered command, whether its executable
  exists, and whether Windows has Sentinel off in Startup apps. It exits with 0 whenever it could read all
  of this, also when autostart is off or will not work.

You can also turn Sentinel off under Startup apps in Task Manager. Sentinel never changes that switch: if
it is off, `enable` still registers the entry and asks you to turn it back on there. Windows does not
document how it stores the switch, so `status` calls a value it does not recognise unknown.

At sign-in an owner that cannot start shows nothing. The reason goes to `diagnostics.log`, and `status`
prints the latest such failure until an owner has started. It cannot be recorded when the data directory
itself is unusable. Finding an owner already running is not a failure.

## Desktop helper

`sentinel-desktop-helper.exe` connects the planned Electron app to Sentinel (ADR 0008). The app's main
process starts it and exchanges JSON with it over stdin and stdout. It asks the owner for any of its
methods, including those that change the [settings](#settings), starts the owner in the background, and manages autostart. It cannot stop the owner (ADR 0006), and
it links no engine code, so it can never open `sentinel.db`.

Each request is one JSON object on one line, in UTF-8, and so is each reply:

```json
{"id": 1, "command": "query", "method": "gaps", "params": {"from": 1790000000000, "to": 1790086400000}}
{"id": 1, "result": {"monitoringState": "Operating", "recordedSince": 1789000000000, "gaps": [], "nextCursor": null}}
```

`id` is text or a whole number, which the reply repeats. Replies come in the order they are ready, not the
order asked, so give each request in flight an id of its own. Unknown fields of a request are ignored.

| `command` | What it does | `result` |
| --- | --- | --- |
| `query` | Sends the owner `method` and, optionally, `params`, as `sentinel query` does, which includes removing a limit from the sign-in entry after a successful `setMaxDatabaseSize`. | The owner's `result`, unchanged. |
| `start` | Starts the owner in the background with the saved [settings](#settings), as `sentinel start --background` does, and replies once it answers. | `{mayEndWithCaller}`: `true` when Windows may end the owner along with whatever started the helper. |
| `autostartStatus` | Reads the sign-in entry. | `{entry}`: `null` when autostart is off. |
| `autostartEnable` | Registers the `sentinel-background.exe` beside the helper, as `sentinel autostart enable` does. It replaces an existing entry, but keeps a size limit that an earlier version put in it. | `{entry}` as it then is. |
| `autostartDisable` | Removes the entry, if there is one. | `{entry}`, which is `null`. |

An `entry` has `command`, the registered command line; `hasExecutable`, whether its executable exists; and
`startupApps`, the switch in Task Manager's Startup apps: `On`, `Off`, or `Unknown`. Monitoring starts at
sign-in only when `hasExecutable` is `true` and `startupApps` is not `Off`. Only the user can change that
switch, so `autostartEnable` succeeds while it is `Off`. Autostart commands take effect one at a time in the
order sent, so one that waits for an unresponsive network path holds up the later ones, and the reply to a
`setMaxDatabaseSize`, but no other request.
None starts or stops an owner now.

A request that fails gets `error` instead of `result`, with `source`, `kind`, and a `message` in English:

```json
{"id": 2, "error": {"source": "helper", "kind": "NotRunning", "message": "No Sentinel monitoring owner is running"}}
```

With `source` `owner`, the owner refused the method, and the rest is its typed error unchanged: the kinds
and the `reason` described above. Recovering and `Failed` monitoring are not errors: the owner answers, and its
`status` says so. With `source` `helper`, `kind` is one of:

| `kind` | Command | Meaning |
| --- | --- | --- |
| `NotRunning` | `query` | No owner is running. |
| `ConnectionFailed` | `query` | An owner seems to be running, but it could not be reached or its answer could not be read. |
| `RequestTooLarge` | `query` | The request exceeds 64 KiB, so it was not sent. |
| `AlreadyRunning` | `start` | An owner is already running. |
| `MissingExecutable` | `start`, `autostartEnable` | `sentinel-background.exe` is not beside the helper. |
| `LaunchFailed` | `start` | Windows did not run `sentinel-background.exe`. |
| `OwnerEnded` | `start` | The new owner ended before it answered; `message` is its reason. |
| `NotAnswering` | `start` | The new owner has not answered after 10 seconds. It is left alone and may still start. |
| `AutostartFailed` | `autostart...`, `query` | The entry could not be read or changed, for the reason in `message`. For `setMaxDatabaseSize`, the limit was saved, but the one in the entry is still there. |
| `StopNotAllowed` | any | The request asked to stop the owner. The owner was not asked. |
| `InvalidRequest` | any | The line is not a request: not a JSON object, nested over 64 deep, or without a usable `id`, `command`, or `method`. `id` is `null` when the request has no usable one. |
| `UnknownCommand` | any | The helper has no such `command`. |
| `InternalError` | any | Something else went wrong in the helper. |

No error ends the helper. It exits when its stdin closes, and the owner keeps running. It does not wait for
requests in flight, so one without a reply may or may not have been carried out. It first writes the replies that
are ready, which the app has one second to read: the helper exits with 0 when all were written in full, and with 1
when they were not, so only then can the last line be cut short. If the helper itself crashes, it exits with
another code and shows no dialog. It is a console program, so start it with no window (`windowsHide` in Node).

## MCP adapter

`sentinel-mcp.exe` lets an MCP client such as Claude Code investigate this machine through
Sentinel's evidence. It is an MCP server over stdio that the client launches. It speaks the
MCP 2025-11-25 handshake (and 2025-06-18 when a client asks for it) and answers the stateless
`server/discover` probe with "method not found", so clients fall back to the handshake. It links
only `sentinel_client`, so it keeps the client's same-user pipe security and can never open
`sentinel.db` (ADR 0005). It never changes the settings, and never starts, stops, or restarts the owner: one must be
running, such as from `sentinel start --background`, for its tools to answer, and when it is not, each tool says so. Starting the owner later
needs no re-registration or client restart.

Its tools are `status`, `anomalies`, `gaps`, `systemSeries`, `processGroupSeries`, and
`topProcessGroups`, each a thin translation of the owner method of the same name, read-only.
Results are the owner's, with every `…UtcMs` field converted to an RFC 3339 UTC `…Utc` field (and
`gaps`' `recordedSince` written in RFC 3339 under its own name), as compact JSON; `status` adds
`nowUtc` from the adapter's clock. Every tool but `status` takes `from` and `to` as RFC 3339
timestamps that must carry an offset, such as `2026-12-09T10:00:00Z` or
`2026-12-09T02:00:00-08:00`, rounded up to a whole millisecond. The two series tools take
`bucketSeconds`, a whole number of seconds greater than zero, sent to the owner as its `bucket` in
milliseconds. A time without an offset, a time that does not parse, a leap second (`23:59:60`,
which Sentinel's clock never names), a `bucketSeconds` that is not a positive whole number, a
missing or unknown argument, or an argument of the wrong type, including `null`, is refused as
invalid arguments before any owner call; every other check, such as `to` before `from`, more than
1,000 buckets, 1 to 20 `groups`, a `topProcessGroups` `limit` from 1 to 100, and `metric` names,
is the owner's, and its message reaches the agent unchanged. For `anomalies` and `gaps`, `limit`
is 50 when omitted, and `cursor` is passed through unchanged. A result over 40,000 characters is
replaced by advice on narrowing the request (for `anomalies` and `gaps`, a smaller `limit` or
range; for the series tools, larger buckets, a smaller range, or fewer groups; for
`topProcessGroups`, a smaller `limit`), and each owner error is explained with what to do next.
The adapter exits as soon as its client closes stdin.

Install Sentinel first, and register the adapter from the install folder, not from a build directory:
building over an adapter that a client is running fails. Register it once for every Claude Code session:

```bat
claude mcp add --scope user sentinel -- "%LOCALAPPDATA%\Programs\Sentinel\sentinel-mcp.exe"
```

If it is already registered from a build directory, run `claude mcp remove --scope user sentinel` first.

For Claude Desktop, add it to `%APPDATA%\Claude\claude_desktop_config.json`, with your own user name:

```json
{
  "mcpServers": {
    "sentinel": { "command": "C:\\Users\\you\\AppData\\Local\\Programs\\Sentinel\\sentinel-mcp.exe" }
  }
}
```

In either client, start monitoring with `sentinel start --background`; no console
needs to stay open.
