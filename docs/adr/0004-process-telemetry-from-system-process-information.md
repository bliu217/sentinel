# Process telemetry comes from the system process list

Sentinel runs as a normal user, and opening each process with `OpenProcess` reached only about 40% of processes on a typical machine and never the WSL virtual machine host (`vmmemWSL`), which is one of the main investigation targets. Process telemetry is therefore read with one `NtQuerySystemInformation(SystemProcessInformation)` call per sampling pass, which returns CPU times, working set, private bytes, and creation time for every process without opening them, at a fraction of the cost.

## Considered Options

- **`OpenProcess` with `PROCESS_QUERY_INFORMATION | PROCESS_VM_READ`** (the original approach) or **`PROCESS_QUERY_LIMITED_INFORMATION`**: both leave protected and elevated processes invisible to a non-elevated user, including `vmmemWSL`.
- **Require elevation**: rejected because a diagnostics agent should not need administrator rights to see its own user's machine.

## Consequences

Microsoft documents `NtQuerySystemInformation` with a warning that it may change between Windows versions. A failed call is reported as a process collection failure through the existing health contract rather than falling back silently.
