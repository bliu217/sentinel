# Autostart runs the owner per user at sign-in

Sentinel must already be recording when an incident happens, so the monitoring owner can start by itself whenever its user signs in. Autostart is an entry in that user's `Run` registry key that launches a windowless background executable. It needs no administrator rights, appears in Task Manager's Startup apps, and keeps ADR 0001's one owner per Windows user with that user's own data directory.

Without a console there is no Ctrl+C, so this extends ADR 0001: the CLI may start the owner in the background and may ask any running owner of the same user to stop cleanly. The desktop GUI may start the owner at the user's request but offers no way to stop it, and closing it never does. A later system tray icon, separate from the GUI, will let the user stop it; until then `sentinel stop` is the way. The MCP adapter may do neither. An investigating agent must not be able to change what Sentinel records.

## Considered Options

- **Windows service.** It would record before sign-in and restart after a crash, but it needs administrator rights to install and normally runs under another account, outside the user's session. That breaks the same-user pipe and per-user data that ADRs 0001 and 0003 rely on.
- **Scheduled task at sign-in, or a watchdog process.** Either could restart a crashed owner, at the cost of more setup and more ways to fail. The owner already recovers from persistence failures (ADR 0002), and there is no evidence yet that the process itself crashes. Reconsider this if `OwnerInterrupted` gaps show that it does.
- **`sentinel.exe` hiding its own console.** Avoids a second executable, but a console window can flash at every sign-in.

## Consequences

Nothing is recorded between boot and sign-in, and an owner that crashes stays down until it is started again or the user next signs in. The background owner stops cleanly at sign-out and shutdown, so those become `OwnerStopped` gaps and `OwnerInterrupted` is left to mean that something went wrong.
