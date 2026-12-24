# Security policy

## Reporting a vulnerability

Please report security problems privately, not in a public issue: use
**Report a vulnerability** on the repository's
[Security tab](https://github.com/TheCleaners/waybox/security/advisories/new).
The report stays private between you and the maintainers until a fix is
released.

Helpful to include: what's affected, how to reproduce it, and what an
attacker could do with it.

## What's in scope

Waybox and everything in this repository:

- the compositor, including its scripting socket (on by default), session lock,
  input handling and the protocols it offers clients;
- wbconf and its Lua pages (`wbconf-lua`, sandboxed);
- the agent tools: `waybox-agent-hub`, `waybox-mcp` and the compositor's
  side of them. Their threat model is in
  [doc/agent-tools.md](doc/agent-tools.md#threat-model-and-security).

Problems in wlroots, Wayland or other dependencies are best reported to
them; if Waybox makes one exploitable, report that here too.

## Supported versions

Fixes go to `master`. This fork hasn't made a release of its own yet.
