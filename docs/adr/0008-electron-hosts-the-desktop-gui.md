# Electron hosts the desktop GUI

The desktop GUI runs in Electron with React and TypeScript, replacing the WebView2 native host that ADR 0001 planned. The main reason is shipping: Sentinel is meant to be packaged for external users, and Electron has mature tools for the installer, uninstaller, and automatic updates. It also supplies the window and tray support that a native host would have to write. The GUI is opened occasionally to investigate, not kept running, so Electron's size and memory use matter less.

Electron does not speak to the owner's pipe itself. A small C++ helper executable links `sentinel_client` and a small library, shared with the CLI, that starts the owner and manages autostart. It does not link the engine. Electron's main process exchanges plain JSON with it over stdin and stdout. This keeps the same-user pipe checks and protocol 2 in C++, for the reasons in ADR 0005: Node cannot set the pipe's impersonation level or identify its server process. React reaches the main process only through a narrow preload bridge and has no Node access.

## Considered Options

- **WebView2 native host.** Links `sentinel_client` directly, has a much smaller installer, and uses the runtime included with Windows 11. The same React UI would look the same in it. Rejected because the window and tray would be ours to write, and the installer and updates ours to assemble from separate tools, which costs most when shipping to external users.
- **A native Node addon instead of the helper.** Saves a process, but adds a Node native build toolchain, and a crash in it takes down the GUI.
- **Running `sentinel query` for each request.** Needs no new code, but starts a process per request and recovers typed errors from exit codes and printed JSON.
- **Running `sentinel.exe` to start the owner and manage autostart.** Needs no shared library, but the helper would have to read errors from printed text.
- **Reusing `sentinel-mcp.exe` as the helper.** It reshapes results for agents and replaces large ones with advice on narrowing the request.

## Consequences

The app ships its own Chromium and Node, adding roughly 100 MB to the download and a dependency that needs regular security updates. While open, the GUI appears in Sentinel's own process telemetry.

ADRs 0003, 0006, and 0007 still apply: the GUI never opens `sentinel.db` or the investigation folders, and it may start the owner but not stop it. Its installer must not remove or overwrite the executables in `%LOCALAPPDATA%\Programs\Sentinel` or the data in `%LOCALAPPDATA%\Sentinel` by sharing either folder unintentionally, and an upgrade that replaces the engine must stop the owner cleanly first.
