# History queries go through the monitoring owner

The MCP adapter and the desktop GUI need historical telemetry, anomalies, and monitoring gaps, not only the latest snapshot. Clients never open `sentinel.db`; they ask the monitoring owner over the same-user pipe, and the owner answers from a separate read-only connection with row and time limits. This keeps the SQLite schema private to the engine, guarantees that no reader can delay a sampling pass or a save, and makes "Sentinel is not running" an explicit answer rather than a silently stale database read.

## Considered Options

- **Clients open SQLite read-only.** History would remain readable while no owner runs, but the schema would become a contract shared across processes and languages, and a long reader under a rollback journal could push the owner into recovery.
- **Owner first, direct read as fallback.** Rejected because it keeps both costs: two query implementations and a public schema.

## Consequences

`sentinel archive` remains a direct read-only reader because it ships in the same binary as the schema; it is not a client in this sense. History is unavailable to clients while the owner is stopped.
