# Tests

Tests cover the pure telemetry math, storage, anomaly detection, process grouping, text encoding, and the monitoring owner and client. Real-Windows smoke tests check that the process collector samples its own process with the same creation time as `GetProcessTimes`, reads substantially every running process without elevation, and reports the WSL virtual machine host as the WSL group when it runs (skipped otherwise).

Framework: **GoogleTest** (v1.15.2 via CMake FetchContent) plus **CTest**. The test binary is `sentinel_tests`; it starts the helper executables `sentinel_test_owner`, `sentinel_test_cli`, and `sentinel_test_background` from the same build directory. It never runs the production `sentinel`, `sentinel-background`, or `sentinel-desktop-helper`, which would reach your own monitoring owner.

`install_test.cpp` is built as `sentinel_install_tests`. It runs `cmake --install`, with and without
`--prefix`, into temporary folders only. The command is given a build directory of the test's own, which sets
the test CLI as the one that says whether an owner is running (`SENTINEL_INSTALL_CLI`, a variable of the
script) and then runs this build's install rules. So a test asks about its own channel and none depends on, or
reaches, the user's owner. To let an owner start in the middle of an install, that CLI is wrapped in a batch
file that waits for the test. That the rules ask the production CLI when nothing is substituted is checked by hand.

The MCP adapter's tests are in `integrations/mcp/tests/mcp_test.cpp`, built as `sentinel_mcp_tests`. They feed JSON-RPC lines to the `sentinel_mcp` server in-process against a real owner on a unique pipe channel with a temporary SQLite database (for the history tools, an owner answering history from saved ticks, anomalies and gaps, whose passes, save failures, and power notifications the test drives), use a scripted pipe endpoint for each owner error kind, and spawn `sentinel_test_mcp`, the production adapter entry point whose owner channel comes from `SENTINEL_TEST_CHANNEL` (`mcp_test_channel.cpp`), over real stdio. CTest runs every test binary.

The desktop helper's tests are in `apps/desktop-helper/tests/desktop_helper_test.cpp`, built as
`sentinel_desktop_helper_tests`. Each installs `sentinel_test_desktop_helper`, `sentinel_test_cli` and
`sentinel_test_background`, the production entry points with the substitutes below, side by side in a folder of its own, sends
JSON lines to the real helper process, and checks its replies: results and typed errors equal to what
`sentinel query` prints against the same owner, no owner running apart from one that cannot be reached, a status
answered while a slow query waits, malformed and unknown requests, refusal to stop the owner, each way a start
can fail, a start from a job that ends the helper, autostart in each state of the Startup apps switch, a slow autostart
command that holds up only later ones, and the exit when stdin closes, also when nobody reads stdout, with the owner left running.
A helper made to abort, as an exception that nothing catches does, must exit without a dialog. It runs on a desktop
that is never shown, so that a failure of this test shows nothing to the user either.

## Layout

| File | What it checks |
| --- | --- |
| `cpu_math_test.cpp` | `fileTimeToU64` dword packing; CPU % for idle-only, busy-only, mixed load, zero delta, backwards counters, idle exceeding total |
| `anomaly_detector_test.cpp` | CPU/memory episode confirmation, threshold boundaries, simultaneous anomalies, and sampling-delay detection |
| `persistence_test.cpp` | Write-ahead logging and conversion of rollback-journal databases, fixed stored event values, read-only reads of unmigrated and per-process databases and of ticks left in the write-ahead log, refusal of an interrupted rollback-journal save, SQLite restart, selected process-group persistence, measured-member counts and their upgrade to coverage unknown, legacy PID reads, retention, size cap, anomalies that go with their ticks under retention, or outlive them under the cap and then go by retention alone, conversion of databases that tied them to it, also when interrupted at any point or already at the size cap, monitoring gaps with their fixed stored causes, retention, and recorded-since time, ticks packed into compressed blocks (reading back exactly, which runs are packed, retried saves, per-process and older history left or packed unchanged, order when the clock moved backwards, failures and interruptions at any point, damaged blocks and block descriptions, data that claims too much, reading while packing), what the owner packs a little at a time (only ticks older than an hour, the freed space returned to the file, ticks that cannot be packed passed over and retried an hour later, never keeping newer ones waiting, ticks saved after the clock moved backwards, giving up at any point when told to stop, also between returning pages and before emptying the write-ahead log, shorter runs after steps cut short and whole blocks again after, a write-ahead log that stays short while steps are cut short, while a reader holds it, and without packing, a full disk reported also at the size cap, another connection that is writing, a long past of per-process rows, a database at its size cap without deleting a tick), deletion of packed ticks (the same history left by retention as from unpacked ticks, the size cap, a save that finds the database full of blocks, a full database where the rest of a cut block takes more space, the latest tick kept, failures and interruptions at any point while cutting a block, unreadable blocks and blocks whose description or index entry is damaged, anomalies told from their packed ticks without unpacking) and the gap an owner start records after them, history queries over packed ticks (equal answers from unpacked, half-packed, interleaved and fully packed history, the time limit while unpacking, damaged blocks, each tick counted once while packing goes on), history summaries (the same answers over long ranges from every form of one history and from histories made up at random, also from summaries alone, ranges that cut through 5 minutes, the clock moved backwards, per-process rows, history packed before there were summaries, summaries that cannot be read, deletion of ticks, also when what is left of a block cannot be summarized, the time limit, which ranges and buckets read ticks, and one summary per 5 minutes), history kept after the size cap deleted its ticks (`KeptHistory`: the same answers over long ranges from every form of one history, with the deleted detail marked between monitoring gaps, also once its summaries are gone or when a block could not be read, and not before anything was deleted, anomalies, captured groups, gaps and `recordedSince` that go by retention alone, the limit that holds while ticks go first, then the oldest summaries, then the oldest anomalies, ticks that cannot be summarized and stay until a save needs their room, a lowered limit reached a little at a time, a failure to do so told from a failure to pack, the gap an owner start records after it), summarizing history that an older version packed (a block at a time, cut short, interrupted at any point and gone on with by the next owner, retried an hour after a failure, and said to be waiting also when a query times out), refusal of a newer database or block format, archive filtering, deduplication, the same records from packed and unpacked history, anomalies whose ticks were deleted for space, and interrupted-append recovery |
| `tick_block_unpacker_test.cpp` | Blocks unpacked in order with helper threads, without, and when the Windows thread pool has no thread to give; the limit on helpers, over all queries and by number of processors and queries; a damaged block reported in its turn |
| `event_attribution_test.cpp` | CPU events with Cursor/WSL context, missing process snapshots, and selected-group retention |
| `process_telemetry_test.cpp` | Configuration validation, system process list decoding (idle process, malformed entries), real-Windows collector smoke tests, process CPU math and invalid deltas, first-sample baselines, process source baseline flags, PID reuse, disappearance, Cursor/WSL grouping, partial group CPU with measured-member counts, and top-group selection |
| `text_encoding_test.cpp` | UTF-8/UTF-16 round trips, empty text, and rejection of invalid UTF-8 and unpaired surrogates |
| `monitoring_test.cpp` | The monitoring owner and shared client; see below |
| `anomaly_episodes_test.cpp` | The `episodes` history query; see below |
| `settings_test.cpp` | The saved settings and the owner methods that change them; see below |
| `install_test.cpp` | Installing exactly the four executables, the default folder of the person installing and prefixes given instead, a prefix relative to the folder the command runs in, refusal without any change while an owner runs, starts during the install, or cannot be asked, replacing an adapter that a client is running, later deletion of its old copies, and putting everything back after a failure halfway, also when the new adapter is already running |
| `monitoring_test_owner.cpp` | `sentinel_test_owner`: a separate-process owner, plus helpers that send Ctrl+C or Ctrl+Break to, or close, another process's console |
| `monitoring_cli_paths.cpp` | Data-path substitutes linked into `sentinel_test_cli` and `sentinel_test_background`, so the production entry points never touch the user's data |
| `monitoring_cli_channel.cpp` | The owner channel substitute linked into both and into `sentinel_test_desktop_helper`, read from `SENTINEL_TEST_CHANNEL`, which also crashes the process when `SENTINEL_TEST_CRASH` is set |
| `autostart_test_location.cpp` | The registry location substitute linked into `sentinel_test_cli` and `sentinel_test_desktop_helper`, read from `SENTINEL_TEST_REGISTRY_KEY`, so no test touches the user's sign-in entries, with a gate that holds up an autostart command |
| `test_environment.h` | How the substitutes above read their environment variables |
| `monitoring_cli_gate.h` | How both hold a process at a gate while a test looks at it |
| `current_user_sid.h` | The current user's SID, for tests that open an owner endpoint themselves |
| `test_support.h` | What the test executables share: an owner scripted by hand, gates, jobs, a process run over stdio pipes, a sign-in entry at a test's own location and one that cannot be changed, and the check that an executable links no engine code |

`SystemCollector` stays out of unit tests. Its CPU transform logic is tested separately; the Win32 reads are thin wrappers.

## Run

From an x64 Developer Command Prompt at the repo root (the Debug development preset; tests are on by default):

```bat
cmake --preset windows-msvc-ninja
cmake --build --preset windows-msvc-ninja
ctest --preset windows-msvc-ninja --output-on-failure
```

Or run the binary directly:

```bat
build\sentinel_tests.exe
```

Disable tests at configure time with `-DSENTINEL_BUILD_TESTS=OFF`.

## Continuous integration

`.github/workflows/ci.yml` runs on every pull request and on pushes to `main`, on a GitHub-hosted Windows Server
runner. It builds the development preset and runs every CTest test, including the install, MCP adapter, and desktop helper tests.

- Hosted runners are elevated, and the process-coverage test skips when elevated. So
  `.github/ci/Invoke-AsStandardUser.ps1` runs the suite as a standard user that it creates on the runner. It refuses
  to run anywhere else.
- `.github/ci/Invoke-TestSuite.ps1` fails the check unless every test ran and passed. The one allowed skip is the live
  WSL host test, and only because WSL is not running. The run's log shows the output of each failed test and the
  reason for each refused skip.
- `.github/ci/Invoke-TestSuite.Tests.ps1` checks that script against small CTest projects of its own. It needs only
  `ctest` on `PATH`, and also runs locally, from a prompt that is not elevated:
  `powershell -ExecutionPolicy Bypass -File .github\ci\Invoke-TestSuite.Tests.ps1`.
- `.github/ci/Test-ProductionOwner.ps1` starts the real `sentinel.exe` owner on the production channel, reads its
  status, and stops it, then starts another to check that the first one's clean stop was saved. It is not a CTest
  test, because locally it would reach your own monitoring owner. It refuses to run as any account but the one CI
  creates.

These stay manual:

| Check | Why |
| --- | --- |
| Real sign-in and sign-out | A job has no interactive sign-in of its own to end and repeat, and the runner is Windows Server rather than Windows 11 |
| Restart and shutdown | Either ends the runner, and the job with it |
| Sleep | Hosted runners cannot sleep and resume |
| No dialog when the desktop helper crashes by a Windows exception, such as an access violation | A test can only tell by letting Windows show its error report, which would be on the user's desktop. Aborting is tested |
| The Startup apps switch | It is set by hand in Windows 11 Settings or Task Manager, which store its state in their own way |
| The live WSL host test | WSL does not run on the runner. The test runs locally, in a non-elevated suite, while WSL is running |
| The install rules asking the production CLI | The install tests always substitute that CLI, so that none reaches the user's owner, and CI runs no other install |
| The production registry location of the sign-in entry | The autostart tests always substitute it, so that none touches the user's entries, and CI runs no `autostart` command of the production CLI |
| How long the history queries take | It is measured in a Release build, while CI builds Debug, and a time limit would fail on a busy runner |

## Cases (`cpu_math_test.cpp`)

- **FILETIME:** high/low `DWORD`s combine as `(high << 32) | low`.
- **CPU %:** Windows kernel time includes idle, so `busy = Δkernel + Δuser − Δidle` and `total = Δkernel + Δuser`.
- **Guards:** `total == 0` → 0%; times going backwards → 0%; usage clamped to `[0, 100]`.

## Shared monitoring tests

`monitoring_test.cpp` exercises the shared client over real same-user Windows named
pipes using protocol 2: `status` with every enumerated value as its name, typed
`UnknownMethod`, `InvalidParams`, and `TooLarge` errors (an oversized response, and
an oversized request refused from its length prefix), an unreachable owner as a
connection error, anomaly episodes in progress and their clearing when recovery
begins a new generation, and, against a scripted pipe endpoint, the exact request a
client sends, a client ignoring unknown response fields, and an unrecognized error
kind decoding as a typed error. Controlled external collection, persistence, and clock inputs cover source
health, saved-only publication, stale snapshots, retry timing and exhaustion,
budget replenishment, bounded diagnostics, log rotation/failure, concurrent reads,
pipe access policy, and cooperative shutdown. A separate `sentinel_test_owner`
fixture proves process independence and cleanup. Every test uses a channel of its own, so
the suite gives the same result while your own owner runs, and never reaches it. The CLI
tests run `sentinel_test_cli`, built from the unchanged production CLI entrypoint, linked with
substitutes for the data-path functions, the owner channel (`SENTINEL_TEST_CHANNEL`), and the
registry location, and with the start and exit gates described below. Its `status` processes
read a running owner, and its duplicate `start` is rejected. It receives real Ctrl+C events and real console-window close events in a hidden
console, records the cooperative stop, releases ownership, and restarts without
touching the user's database. `sentinel query status` and `sentinel status` print the
protocol 2 status from a real CLI owner, and typed errors and an unreachable owner
give distinct exit codes. With `SENTINEL_TEST_DATA_DIRECTORY` set, CLI processes
share one data directory: `archive add` runs repeatedly beside a real CLI owner, which
stays Operating with no persistence diagnostics, and `archive` with no owner leaves the
database byte-for-byte unchanged. Hourly retention is verified through the production
SQLite engine with controlled clocks, without restarting the owner. So is packing: the owner
packs only ticks older than an hour, one block between two passes, and the next owner goes on
where it stopped. With a controlled engine, packing waits for enough time before the next pass and
for monitoring to operate, is told to stop by its time limit, a stop and a suspend, rests longer
after a slow step, and a failure is reported once a day and retried without recovery. A history summary
that cannot be saved is such a failure and leaves its ticks unpacked. When ticks are deleted instead, at the owner's start or
to make room for a save, such a failure is reported and stops neither, while a block that cannot be saved still does. The owner
summarizes history of an older version between passes, one block at a time, and reports a failure once.
`archive add` runs as a separate process before, while, and after a real CLI owner packs the history it
reads, with byte-identical records, and the MCP adapter's tests ask every history tool the same.
The MCP tests also ask every history tool over a time whose ticks were deleted for space.
How long packing, summarizing and answers over 30 days take, and how much packing delays passes, is measured by hand in a Release build, never asserted.
The existing process collector smoke check remains enabled.

`sentinel stop` is exercised through the production CLI entry point as separate processes
(`CliStopTest`), on the test's own channel and data directory: the command returns only once the owner process has
exited and the next owner records an `OwnerStopped` gap; it works on a `Recovering` and a
`Failed` owner; it succeeds with no owner; several at once all succeed; against a scripted
owner, it fails after 10 seconds without ending a process that does not exit, and names Ctrl+C
when the owner answers `UnknownMethod`. The same fixture checks Ctrl+C, Ctrl+Break, and a
duplicate `sentinel start`. Over the pipe, the owner does not begin to stop until its answer has
been read, and refuses `stop` with parameters. An exit gate (`SENTINEL_TEST_EXIT_GATE`) holds an
owner between giving up its endpoint and exiting: `stop` waits for that process, also when a new
owner already runs, and reports it when time runs out. It also waits for a killed owner that
Windows is still ending. One deadline covers a busy endpoint and one
that never answers. What a sign-out does to a foreground owner is not driven by a test.

`sentinel start --background` is exercised by `BackgroundOwnerTest`, which installs the production
CLI and background entry points (`sentinel_test_cli` and `sentinel_test_background`, with the channel and data
directory substituted) side by side in a folder of its own: the new owner answers when the command
returns, has no visible window, does not keep the caller's output file open, and stops with `sentinel stop`;
an owner already running, a missing or unusable executable, a data directory that cannot be
created, and no answer within 10 seconds each fail with their reason, and a running owner is named
also when the executable is missing or unusable; a start gate
(`SENTINEL_TEST_START_GATE`) holds an owner before its endpoint exists, to show that the command
waits for the answer; the size cap reaches the owner, and an invalid one is refused alike by
`start`, `start --background`, and `sentinel-background` itself; and the owner outlives its console
window and, where Windows lets it leave, a job that ends what the terminal started. In such a job that
it cannot leave, it ends with the job, and the command warned of that; in one that ends nothing, there is no
warning. The production `sentinel-background.exe` is only read, never run, to check that it is a Windows
program, which gets no console. The session-end messages Windows sends are
sent to the owner's window: the clean stop is saved before the message is answered, so killing the
owner right after still gives `OwnerStopped`; a cancelled session end leaves it running; and an owner killed
before being told gives `OwnerInterrupted`. A real sign-out, restart, and shutdown are checked by hand.

`sentinel autostart` is exercised by `AutostartTest`, on the same installed entry points with a registry
key of each test's own, deleted afterwards: the exact command `enable` registers, its replacement, and the
refusals that change nothing, up to the 260-character limit; `disable` with and without an entry; `status` for a
missing executable, for each kind of Startup apps value, which is never written, and, with a failing exit code, beside
a diagnostic log that cannot be read; and neither command
starting or stopping an owner. Signing in is simulated by running the registered command as it stands: it starts an owner, with a registered size limit in effect,
a failure is logged and reported until an owner starts, and an owner already running is neither.
A failed `start --background` is not reported as an autostart failure. Real sign-ins, and the production
registry location, are checked by hand.

The saved settings are exercised by `SettingsTest` (`settings_test.cpp`) over the owner's pipe, with controlled
sampling passes and a settings file of each test's own: the defaults without a file; the saved limit beside the one in
use until the next owner; refused limits, names and parameters, which change nothing; a tracked group saved on
every tick from the next pass until it is untracked, in one generation; matching whatever the case, in any script,
and by executable alias; the 20-group limit; changes while `Recovering` and `Failed`, kept by the next owner; a write
held up while passes, saves and reads go on, and a change answered during a slow pass; a write that Windows refuses;
a new file cut short before it took the old one's place; damaged files of many kinds; a file that cannot be read or is from
a newer version, which no change replaces; and changes sent at once. `BackgroundOwnerTest` checks the same
file through the production entry points: each way to start with and without the size option, a quiet process of
the test's own that is saved once tracked, the diagnostic of a damaged file, an owner held while it reads the file, which no other can then own or change, and owners killed while they save changes, which leave
settings that are whole and no older than the last answered change. A power loss during a write is not tested.

`AutostartTest` also checks that `enable --max-db-size-mib` has the running owner save the limit, that it changes
nothing without an owner, with one too old to save it, or when the entry cannot be made, and that a limit an earlier version registered
keeps working and is kept by `enable` alone. `sentinel query setMaxDatabaseSize` removes such a limit, but not when
no owner runs or the owner refuses, and both commands say so when the limit was saved but the entry cannot be changed. The desktop helper's tests change the settings through a real owner,
which removes such a limit from the sign-in command, and the MCP adapter's tests check that no tool reaches the settings methods.

The `anomalies` history query is exercised the same way, against an owner reading a real
temporary SQLite database: the half-open occurrence range with captured process groups
and the monitoring state, filters by type and by process group (case-insensitive beyond
ASCII, known executable aliases only, answers in canonical names), `InvalidParams` for
malformed or unknown parameters and times beyond the clock's range, pages of 200 that
return every anomaly exactly once even when pages split anomalies sharing one occurrence
time, pages of a requested `limit` (1, 50, none, and a limit changed between pages) that
still return every anomaly exactly once, answers while `Recovering` and `Failed` under
injected persistence failure, `Unavailable` (not an empty list) when the read-only
connection cannot open, a 4 MiB page refused as `TooLarge`, and, with a controlled query
clock, a query past its time limit answered `Unavailable` with reason `Timeout` while
sampling passes keep saving through the production engine, and a database held under
another connection's exclusive write lock answered `Timeout` within the query's limit
rather than after SQLite's own lock wait. A client waits for an answer longer than that
limit. `sentinel query anomalies --params ...` reads a real CLI owner's database
filtered by type and group alias, and pages it with a `limit` of 5, and `sentinel query episodes --params ...`
reads whole episodes of one type from the same database. A `limit` of 0, 201,
a fraction, a string, or another non-integer is `InvalidParams` for both `anomalies` and
`gaps`, while 1, 200, and `null` are accepted.

The `episodes` history query is exercised by `anomaly_episodes_test.cpp` against an owner whose own sampling
passes, detector, recovery and restarts saved the history: whole episodes with their peak and captured groups for
every way a range can overlap them, episodes of one type kept apart and of two types overlapping, sampling
delays as moments, pages that split ties, an episode in progress from the moment its start is committed, also
before the monitor has published that tick, and until its end is confirmed, an end that was not observed after an owner ended, a
recovery, a recovery hidden in a suspension gap, also when usage then neither stays high nor low, and a failure that no other
recovery attempt follows, episodes before, during and after which the clock was set back, answers while `Recovering` and `Failed`, a start deleted by
retention, also of an episode still in progress, a peak that says when it is that of some of its ticks and is absent once all are gone, also when they were deleted to save
space, without then reading all other ticks for it, equal answers from unpacked,
half-packed and packed history with overlapping blocks, `Timeout` while unpacking, `Unreadable` for a damaged block it
needs, ticks packed during the query, and an older database without gaps or captured groups.

The `systemSeries` history query is exercised against the same kind of owner: CPU and
memory minimum, average, and maximum per bucket with the monitoring state, a partial
bucket's `tickCount` against `expectedTickCount` from the sampling interval, a shorter
final bucket, an empty bucket and a tick without a system sample reported with `null`
statistics rather than interpolated values, exactly 1,000 buckets answered and more
refused as `InvalidParams` along with malformed parameters and times beyond the clock's
range, a distant but representable range answered exactly, answers while `Recovering`
and `Failed`, and `Unavailable` when the database cannot be read.
`sentinel query systemSeries --params ...` buckets a real CLI owner's saved ticks.

The `processGroupSeries` and `topProcessGroups` history queries are exercised against
the same kind of owner: per-bucket CPU, working set, and private bytes statistics for
two groups requested by executable alias and in another case and answered under
canonical names, the lowest member coverage of each bucket (such as 11 of 14), passes
without a measured member counted in `tickCount` but left out of CPU, coverage unknown
(`null`) for rows saved before measured-member counts, including a bucket that mixes
them with newer rows, no coverage from ticks that saved a group without members, empty
buckets for a group never saved, listed in `unsavedGroups` beside the at most 100
`savedGroupNames` and the full `savedGroupCount` of the range, and none of those fields
when every requested group was saved, one read of the range either way, one answer for
names that mean the same group, rows saved under any alias of a group matched by any of
its names and ranked as one canonical group, several groups and an alias answered from one request in the order
requested, names that differ only in case beyond ASCII taken as one group and ranked
as its row with the most private bytes spells it, the lowest
coverage taken by share of members rather than by count, ties ranked by name ignoring
case, a read past the time limit given up and answered `Unavailable` with reason
`Timeout`, ranking by average CPU (a never-measured group last) and by average
working set within the range and limit, ranking by `CpuTime` (a steady group above a
brief burst, unmeasured ticks adding nothing, aliases added together, never-measured
groups last, one read of the range within the time limit) with `cpuPercentOfRange` in no
other ranking, unclamped, and `null` for a never-measured group and for a range shorter
than one sampling interval, `InvalidParams` for malformed or unknown
parameters and for more than 20 group names, answers while `Failed`, and `Unavailable` when the database cannot
be read. `sentinel query processGroupSeries` and `sentinel query topProcessGroups`
read a real CLI owner's saved ticks. `persistence_test.cpp` reads both from an
unmigrated database as coverage unknown, and gets empty buckets and no ranking from one
that never saved process groups. It also asks `systemSeries` and both of these over
packed history: the same answers as before packing, also when a range or bucket cuts
through a block or the clock had moved backwards, `Timeout` when unpacking runs past the
limit, `Unreadable` for a damaged block, and each tick counted once while more are
packed during the query. How long these queries take is measured by hand in a
Release build, never asserted, so a busy machine cannot fail the suite.

Monitoring gaps and the `gaps` history query are exercised against owners saving to a
real temporary SQLite database: after an injected persistence failure and recovery, one
`Recovery` gap covering exactly the interval without saved ticks; owner downtime as
`OwnerStopped` after a cooperative stop and `OwnerInterrupted` after an owner ended
without one; a database created before gap tracking reporting `recordedSince` as the
upgrade time with no backfilled gaps; gaps overlapping the half-open range, including
one that started earlier; pages of 200, and of a requested `limit` that may change
between pages, returning every gap exactly once, even when pages split gaps sharing one
start time; `InvalidParams` for malformed or unknown parameters; answers while `Failed`;
`Unavailable` when the database cannot be read or holds a gap cause this version does
not know; and a clean stop that cannot open the database while recovering, which is
reported as a failure and leaves the next owner to record `OwnerInterrupted`; and, after
an owner that saved no tick, a next gap that starts where the earlier one ended instead
of overlapping it. Through the production CLI entry point, an owner stopped with Ctrl+C
and then restarted yields an `OwnerStopped` gap, and a killed owner then restarted
yields an `OwnerInterrupted` gap, read with `sentinel query gaps`, also one page each
with `limit` 1. `persistence_test.cpp` checks that stored gap causes, including
`Suspension`, keep their meaning, that gaps older than retention disappear while `recordedSince` advances, that the size
cap deletes ticks without either, that after retention
removes every tick the next downtime gap starts at `recordedSince`, and that an
unmigrated database has no gaps and no `recordedSince` until an owner starts.

Suspension is exercised through the client against an owner saving to a real temporary
SQLite database, with suspend and resume delivered through an injected power-notification
input and controlled clocks (`SuspensionTest`): a suspend and a resume 40 minutes later
yield one `Suspension` gap and no sampling delay, with no pass saved between them; a
late pass on an awake machine, before a suspension and after the first pass following a
resume, still raises a sampling delay and is not a gap; an anomaly episode in progress
and the monitoring generation are unchanged across a suspension, and the episode later
ends in the same generation; a suspension while recovering is one `Suspension` gap; a
resume whose suspend was missed is still a `Suspension` gap with no sampling delay; a
suspend whose resume never arrives pauses sampling for at most a minute of awake time
(an injected awake clock that excludes sleep), then sampling continues with a
`Suspension` gap, no sampling delay, and a `power` failure; and a pass during which the
machine sleeps and wakes (notifications delivered from inside collection) is discarded,
so it raises no sampling delay and the gap starts at the last tick before the sleep.
An owner subscribed to real Windows power notifications keeps operating without a
failure, and an owner whose subscription is refused keeps monitoring and reports a
`power` failure. Ending a real subscription while a Windows callback is running is not
driven by a test, because Windows delivers callbacks only on real power transitions. Putting the machine to sleep is checked manually with `sentinel query gaps`.

`persistence_test.cpp` additionally covers stable tick replay after reopen,
rollback, and failures after commit or during maintenance.
Regression coverage also checks original SQLite error codes after rollback and
open failure, diagnostic evidence across engine recreation, throttled process
exclusion summaries, recovery without savable data, and baseline-only recovery.
Real status processes read the owner during recovery and after retry exhaustion.
