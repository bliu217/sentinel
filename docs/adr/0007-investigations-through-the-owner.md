# Investigations go through the monitoring owner

The desktop GUI, and later an investigating agent, must list, read, create, and extend investigations. They ask the monitoring owner over the same-user pipe, as they do for history (ADR 0003), and never open the investigation folders themselves. This gives every client one implementation of the folder format, its locking, and its repair of interrupted writes, and lets the owner copy evidence straight from history.

## Considered Options

- **Each client reads the folders directly.** Investigations are permanent files, so they would stay readable while no owner runs, but the folder format would become a contract shared across processes and languages, and creating or extending one would still need the owner for history.

## Consequences

Clients cannot open investigations while the owner is stopped. The owner gains methods that write to the user's Documents folder, so that work must never delay a sampling pass or a save. `sentinel archive` keeps working on the folders directly, with or without an owner, as ADR 0003 allows, so both writers must respect the same lock.
