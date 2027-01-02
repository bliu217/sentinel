# Sentinel

Sentinel records Windows telemetry so resource pressure and incidents can be investigated afterward.

## Monitoring

**Monitoring owner**:
The single running Sentinel instance responsible for collecting and retaining telemetry for a Windows user, independently of connected viewers.
_Avoid_: GUI-owned monitoring, per-client collector

**Autostart**:
The user's choice to have the **Monitoring owner** start whenever they sign in to Windows. It says nothing about the current session, and nothing is recorded between boot and sign-in.
_Avoid_: run on boot, startup, service

**Monitoring generation**:
A continuous run of the monitoring engine between creations, across which collection baselines and anomaly detection state can be maintained. Recovery begins a new generation and interrupts anomaly episode continuity.
_Avoid_: owner instance, monitoring session

**Monitoring gap**:
A recorded interval in which the **Monitoring owner** saved no **Ticks**, with its cause: recovery, **Suspension**, or the owner not running. Gaps are evidence, not merely missing data.
_Avoid_: outage, hole, missing data

**Suspension**:
An interval during which the machine itself was asleep or hibernating, so no telemetry could exist. A suspension is never a **Sampling delay** or any other anomaly: it is recorded only as a **Monitoring gap**, and it does not by itself begin a new **Monitoring generation**.
_Avoid_: sleep lag, pause

## Telemetry

**Sampling pass**:
One attempt to collect system telemetry and process-group telemetry together. Either source can be unavailable for that pass.
_Avoid_: merged latest values

**Tick**:
The saved record of one **Sampling pass**, together with the anomaly events detected on it.
_Avoid_: sample row, snapshot (when meaning the saved record)

**Pack**:
To move older **Ticks** into a **Block**, where they take far less space and lose nothing. Packing never changes what history says, only how it is kept.
_Avoid_: archive, compact, summarize

**Packed tick**:
A **Tick** kept in a **Block**. It is the same tick as before, with every measurement and its anomalies, and every question about history gets the same answer from it.
_Avoid_: archived tick, compressed tick, old tick

**Block**:
A short run of consecutive **Ticks** that were packed together. Unlike a **History summary**, it holds the ticks themselves, not statistics made from them.
_Avoid_: chunk, batch, segment

**History summary**:
The saved statistics of the system and of each **Process group** over one fixed, short stretch of time. It can outlive the **Ticks** it was made from, so a stretch with a summary but no ticks was recorded and has lost only its detail: its ticks were deleted to save space.
_Avoid_: rollup, aggregate, total, compressed history

**Process group**:
The processes that share one application identity, such as all Cursor processes or the WSL virtual machine host, reported together. Its CPU covers only the members that had a measurement on that **Sampling pass**, and states how many members that was.
_Avoid_: application, app (in telemetry), process family

**Tracked process group**:
A **Process group** the user chose to have saved on every **Tick** from then on, however quiet it is. Any other group is saved only on ticks where it was among the busiest.
_Avoid_: pinned group, watched process

## Anomalies

**Anomaly episode**:
A continuous period in which a confirmed threshold condition, such as high CPU or high memory, held, bounded by its Started event and its Stopped event when one was observed. An episode never spans two **Monitoring generations**.
_Avoid_: incident, spike, alert

**Sampling delay**:
An anomaly in which consecutive **Sampling passes** on an awake machine were further apart than intended, indicating that the machine or Sentinel was running late.
_Avoid_: collection lag, sampling lag

## Investigations

**Investigation**:
A named, permanent collection of evidence that the user chose to copy out of Sentinel's history, for looking into one problem. It outlives the history it was copied from, and later changes to that history never alter it.
_Avoid_: archive, project, saved group
