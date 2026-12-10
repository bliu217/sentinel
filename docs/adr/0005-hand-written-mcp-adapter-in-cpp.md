# The MCP adapter is hand-written C++ on the shared client

The MCP adapter is a separate `sentinel-mcp.exe` that links only `sentinel_client` and implements the MCP stdio protocol itself with nlohmann/json, rather than using an official MCP SDK in TypeScript or Python. The client library's pipe connection is more than framing: it derives the pipe name from the user's SID, connects at identification-only impersonation, and verifies that the pipe's server process runs as the same user, so another process cannot pose as the monitoring owner. Node cannot set those flags or identify the server process, and a Python port would be a second copy of that security code and of protocol 2, the single contract ADRs 0001 and 0003 keep in C++. A tools-only stdio server needs only a handful of messages, so owning them costs less than a second runtime, toolchain, and protocol implementation.

## Considered Options

- **TypeScript or Python with an official SDK, speaking protocol 2 directly.** The SDK would track MCP revisions and generate tool schemas, but the adapter would lose the owner impersonation check (Node) or duplicate it (Python), and every user would need that runtime installed.
- **TypeScript with an official SDK, shelling out to `sentinel query` per call.** Keeps pipe security and protocol 2 in C++, but still needs Node, spawns a process per call, and recovers typed errors from exit codes and printed JSON. This remains the fallback if keeping up with MCP revisions by hand becomes too costly.
- **A community C++ MCP library.** None is official; the candidates are small single-maintainer projects, some on outdated revisions or under GPL.

## Consequences

The adapter follows MCP revisions by hand. It implements the 2025-11-25 handshake and answers the stateless 2026-07-28 `server/discover` probe with "method not found", so clients fall back to the handshake; supporting the stateless form is later work. Because the adapter links no SQLite or collector code, ADR 0003's rule that clients never open `sentinel.db` is enforced at link time.
