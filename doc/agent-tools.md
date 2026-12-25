# Agent tools: a desktop broker for AI assistants

*A proposed standard for letting AI assistants use the desktop safely,
across compositors and desktops. Waybox is its first implementation.
Interface names are the proposed shared ones (`org.freedesktop.*`); see
"Names" for what's used until they're agreed.*

## Why

On an open desktop, an AI assistant can be given access piece by piece:
- a screenshot tool;
- an input injector;
- an MCP server per program.

Each piece is trusted completely or not at all. No one defines the layer
that makes this safe: who may do what, who asked the user, what's showing
while it happens, how to stop it, and what was done.

Nor is there a way for the desktop's parts to contribute. A panel knows
the battery, network and media player. A launcher knows the installed
applications. A notification daemon knows what was said. Today each would
have to be its own MCP server, configured separately in every AI client,
each with its own idea of safety.

This proposal puts one **broker** between assistants and the desktop. Any
component can offer **tools** to it, and any panel can show its **state**.
The pieces use what already exists:
- **MCP:** what models understand.
- **D-Bus:** how desktop components find each other and broadcast state.
- **Portals:** how a desktop asks the user.

## Goals and non-goals

**Goals:**
- **Model-agnostic and local-first.** Any MCP client works, including local
  models. Nothing requires sending desktop contents off the machine.
- **One place for policy.** Levels, consent, audit and the stop key apply to
  every tool, whoever provides it.
- **Easy for components.** A program contributes tools with an MCP endpoint
  and a manifest, and needs no compositor-specific API.
- **Portable.** The same provider works under any desktop that has a broker.
- **Graded, user-owned power.** Safe defaults. Any guard can be lowered or
  turned off by an informed user, from the user's own settings, never by an
  assistant or a client's configuration.

**Non-goals:**
- **The assistant itself.** Its UI and its model are the MCP client's
  business.
- **Defending against other programs of the user.** A program running as
  the user can already do what it likes in the session. The levels defend
  against what an *assistant* can be talked into: prompt injection through
  window titles, web pages, documents. The design must still never make such
  a program *more* powerful, for example by letting it grant itself access
  (see "Threat model and security").

## Roles

| Role | What it is | Examples |
|---|---|---|
| **Agent** | an MCP client acting for the user | Claude Code, a local-model frontend |
| **Shim** | a thin stdio MCP server the agent starts; connects to the hub | `waybox-mcp` |
| **Hub** | the per-session broker: aggregates providers, applies policy, keeps the audit, publishes state | `waybox-agent-hub` |
| **Provider** | offers tools (and resources) to the hub | the compositor, a panel, a launcher, Lua scripts |
| **Surface** | shows the hub's state, offers stop and revoke | a panel module, a notification |
| **Consent UI** | asks the user; trusted, drawn by the compositor | the compositor, through the compositor interface |
| **Portal** | the door for sandboxed agents and providers | `org.freedesktop.portal.Agent`, its backend the hub |

The compositor plays three of these roles: a provider (windows, desktops,
outputs), the consent UI, and the only party able to capture the screen,
synthesize input, or enforce the stop key.

The hub is desktop-neutral, as xdg-desktop-portal is: what differs from one
desktop to another is behind **the compositor interface**
(`org.freedesktop.AgentCompositor1`, below), which each compositor
implements. Waybox implements it like any other compositor would; the hub
needs nothing of Waybox's own.

```
 host agent ──stdio MCP── shim ──────────────┐
 sandboxed agent ── portal (Agent) ──────────┤
                                             hub ── providers (MCP over sockets):
                                              │       the compositor's, panel, launcher, scripts,
          D-Bus state (AgentHub1) ────────────┤       sandboxed ones through the portal
          (surfaces)                          │
                                              └── compositor interface (AgentCompositor1,
                                                   peer-to-peer D-Bus on an inherited socket):
                                                   consent, confirmations, capture, input,
                                                   the stop key
```

**Why a hub and shims, not one server per agent:**
- **Two agents at once.** An agent starts its MCP server itself, so two
  agents would otherwise get two brokers, with two audit logs and two ideas
  of what's granted.
- **One state for surfaces.** There's no single state for a panel to show
  without the hub.

The hub is one per session, **started by the compositor**:
- **A private connection:** the compositor gives the hub a connection of its
  own (a socket inherited at launch), carrying the compositor interface. It
  is the only channel through which consent, capture and input are
  requested; nothing else can reach them.
- **The compositor's tools** come over a second inherited socket, as MCP
  (named by `AGENT_COMPOSITOR_TOOLS_FD`): the compositor is a provider like
  the others, with an installed manifest (`Mode=compositor`), whose `Id`
  it names in `Hello` (`provider`).
- **Where shims find the hub:** `$XDG_RUNTIME_DIR/agents/tools/agent`, in
  a directory only the user can enter, made so by the hub; a desktop that
  puts it elsewhere names it in the session's environment
  (`AGENT_TOOLS_SOCKET`).
- **Independent of Waybox's IPC:** both sockets work with Waybox's general
  IPC socket turned off (its default).
- **On other desktops:** their compositor starts the hub the same way,
  implementing the compositor interface. A desktop whose compositor doesn't
  (yet) can start the hub as a systemd user unit; with no compositor
  interface, it has no consent it can trust, so it offers no tool above
  `read` and `content`.

There are no well-known names in the trust path that another program could
claim first.

**The hub's lifetime:**
- **Off until the user turns it on:** the compositor starts the hub only
  while `Enabled=true` (settings, below), read at start and whenever the
  desktop's settings are applied; turned off, the hub is ended, and
  nothing of agent tools runs.
- **The compositor supervises it:** restarted with a growing delay; after
  too many crashes in a short time (a tunable), not again, and the user is
  told (a notice, and the indicator showing the hub unavailable). Applying
  the settings again gives it another go. A hub that closes its socket
  is ended, and counts as a crash.
- **When the hub's socket closes,** the compositor closes every open
  question, ends capture and input, and clears the activity it showed: all
  safe even if the hub was in a bad state. It keeps the stopped state, if
  assistants were stopped (see "The indicator").
- **What survives a restart:** the settings, approvals, bindings and the
  audit (files). Grants and open questions don't: they end, the safe way.
- **Sandboxed agents** (through the portal) can't reconnect by themselves:
  their socket closes, and they call `ConnectAgent` again; with their
  `restore_token`, without a question.
- **Shims reconnect by themselves** and pick up where the agent was: a
  shim keeps the agent's `initialize` (older revisions) or its open
  `subscriptions/listen` requests (2026-07-28) and sends them again to the
  new hub, then tells the agent its tools changed. An `initialize` the old
  hub hadn't answered is answered by the new one. Calls that were running end
  as **outcome unknown** (see "Calls"): the shim answers each with "the
  desktop's hub restarted while this ran; it may or may not have taken
  effect: check before doing it again". Never "call again": a command, a
  close or a post may already have happened.
- **The audit is append-only:** lines are only ever added to the current
  file, never rewritten; rotation renames the file and starts a new one.
  One line is one write, so lines never interleave; one that can't be
  written whole (a full disk) is taken back, and after a crash inside a
  line the next starts on a line of its own. Durability is a
  tunable (`AuditSync`): by default the lines that matter as evidence
  (capture, input, exec, confirmations, grants, the stop key) are synced to
  disk as they're written (`fdatasync`); the rest may be lost in a crash or
  a power cut, and the audit says so when it starts after one.

**Agents on another machine:** the hub never listens on the network.
- **A local client with its model elsewhere** (a cloud service, a model
  server on the LAN) is a local agent: nothing more is needed.
- **A client elsewhere** (an assistant on a phone, a web page) reaches the
  desktop through a **bridge**: a program on this machine that
  authenticates to the remote side its own way, and connects to the hub
  as any agent does, bound to a profile like any other. Its binding is
  marked `remote`, so questions and the indicator say "an assistant
  connected from another device".

**The indicator** (the compositor's; switchable) shows the assistants'
state, one at a time, the first that applies:
1. **stopped**, until the user resumes: kept through hub crashes and
   restarts;
2. **unavailable**, while the hub is down or past its restart limit;
3. **capture or input active**, while either runs; a capture, quick as it
   is, held for a few seconds after it so it's seen, naming the assistant
   by its binding's label (the user's own name for it; "an unbound
   assistant" without one), never by anything a window or agent says;
4. **idle**, or hidden, otherwise.

A hub crashing never makes it look as if assistants were resumed, or
healthy while the hub is down.

## Providers

### Where things are

Everything for agents sits under one `agents/` folder in each XDG
location, beside Agent Skills' (`agents/skills/`: Fedora installs skills to
`/usr/share/agents/skills/`, and the Agent Skills proposals point the same
way):

| | System (`$XDG_DATA_DIRS`, `$XDG_CONFIG_DIRS`) | The user's |
|---|---|---|
| Provider manifests | `/usr/share/agents/tools/` | `$XDG_DATA_HOME/agents/tools/` |
| Agent integration files | `/usr/share/agents/clients/` | `$XDG_DATA_HOME/agents/clients/` |
| Fallback integration files | `/usr/share/agents/clients/fallback/` | `$XDG_DATA_HOME/agents/clients/fallback/` (still a fallback) |
| Skills (Agent Skills) | `/usr/share/agents/skills/` | `$XDG_DATA_HOME/agents/skills/` |
| Settings, tunables | `/etc/xdg/agents/tools/settings.ini` | `$XDG_CONFIG_HOME/agents/tools/settings.ini` |
| Token files | | `$XDG_CONFIG_HOME/agents/tools/tokens/` |
| Audit, confirmed settings, bindings | | `$XDG_STATE_HOME/agents/tools/` |
| The hub's sockets | | `$XDG_RUNTIME_DIR/agents/tools/` |

The user's entries win over the system's, file by file, as XDG has it;
the settings are the exception, read key by key (see "Where the settings
live").
The spec backs XDG paths for skills too, so an agent finds the desktop's
skill (below) and the distribution's where it finds its own.

### The manifest

A provider installs a manifest in `$XDG_DATA_DIRS/agents/tools/` (system,
from a package) or `$XDG_DATA_HOME/agents/tools/` (the user's):

```ini
[Provider]
Id=org.waybar.Waybar
Name=Waybar
# How the hub reaches it: started by the hub (activated), a program
# already running that connects to the hub (registers), or the
# compositor's own tools, on the socket it hands the hub (compositor).
# (A fourth, hosted, is for providers the compositor hosts: their
# manifests come from it, never from these folders.)
Mode=registers
Exec=/usr/bin/waybar
Description=Battery, network, audio and media state from the panel

[Tool get_battery]
Sensitivity=read
Description=Battery charge and state

[Tool media_play_pause]
Sensitivity=act
Description=Play or pause the current media player
```

**Provider fields** besides those above:
- **Version:** the manifest format's version (`1`); see "Future-proofing".
- **Icon:** an icon theme's name or a path, as desktop files have it,
  shown on the approval card and in the settings. It's the provider's own
  claim, as its name is: the card shows its `Id` and program beside it.
  Without one, the settings show the icon of the app whose id is the
  provider's `Id`, if there's one, else a generic one.
- **McpName:** the provider's name in the MCP registry's `server.json`
  (`io.github.user/server`), when it's also published for MCP clients:
  the same program then needs only this file to join the hub.
- **X-...:** keys of a vendor or desktop of its own; others ignore them.
- **Translations:** `Name[fr]=`, `Description[fr]=` (the provider's and each
  tool's), `Title[fr]=` (each tool's), as desktop files have them. The user reads their language in
  the approval, the questions and the settings; agents always get the
  untranslated description, the one approved, so it doesn't change with
  the locale.
  - **What's pinned:** the untranslated text, and the translations in the
    user's languages at the approval (their locale's, in its order), so a
    provider can't tell the user one thing and the model another. A
    changed one of those makes the provider pending again. The approval
    keeps those languages (`Languages=`, beside its digest).
  - **Shown beside the untranslated text:** where a translation on a card
    differs from what assistants read, the card shows both.
  - **Only pinned translations are shown;** in another language the
    untranslated text is. So a translation added or changed in a language
    the user doesn't use asks nothing (a distribution's translation
    updates don't send the user back to approve), and can't mislead.
  - **A language the user takes up later:** the provider stays approved,
    shown untranslated in it, and `Providers` lists it (`new_languages`);
    the settings offer to review that language's translations (`Propose`
    kind `provider`: the compositor's confirmation, each beside the
    untranslated text); approved, they're pinned with the rest.

**Tool fields:**
- **Title:** what the tool does, in a few words for people ("Close a
  window"): what questions and settings lead with, in the user's language
  when a pinned translation has it. Agents get the untranslated one, as MCP's `title`.
  Without one, a question leads with the tool's name made readable.
- **Description:** what's shown to the user when approving, and the *only*
  description agents ever see. Tool names and descriptions reach the model,
  so they're an injection channel: the hub never passes on what the provider
  says over MCP. A live description that differs from the approved one is
  ignored and logged.
- **Sensitivity:** how dangerous the tool is. The levels key on it (below).
- **Reach:** `local` (the default) or `outside`: whether the tool sends or
  fetches anything beyond the machine (a web service, another device),
  whatever its sensitivity: a `read` tool fetching a web page and an `act`
  tool posting to a service are both `outside`. Approved with the
  manifest; a change makes the provider pending again. It gives MCP's
  `openWorldHint`, and the flow guard keys on it.
- **Secret:** argument names whose values are redacted in the audit
  (`Secret=password,token`).
- **OnceOnly:** a boolean argument's name: a call with it set to true is
  never covered by a grant, and its question offers "once" only (as
  `exec`'s does). For a step stronger than the tool's usual call, such as
  `kill_window`'s `force`.
- **Replaces:** a string argument's name and the user's file it is the
  whole new content of (`Replaces=rc_xml $XDG_CONFIG_HOME/waybox/rc.xml`;
  the path starts `~/`, `$HOME/`, `$XDG_CONFIG_HOME/`, `$XDG_DATA_HOME/`
  or `$XDG_STATE_HOME/`, the hub spelling the folder out from its own
  environment). Its question shows the change to that file, and the call
  is refused if the file changes before it runs (see "A file replaced is
  shown as the change"). Approved with the manifest like the rest.
- **Untrusted:** `yes` (the default) or `no`: whether its results can carry
  text an application or another party controls; the flow guard keys on
  it (see "Where data comes from").

**Why a manifest at all, when MCP lists tools:**
- **Before the provider runs.** The user sees and approves a provider and
  its sensitivities before it ever runs.
- **A declaration, checked at runtime.** It is the provider's promise, and
  the hub holds it to that: a tool not in the manifest, or one whose MCP
  annotations contradict the manifest, is refused and logged.
- **The whole model-facing definition is seen, then pinned,** not only
  the description. Each tool's definition (its input and output schemas
  with every text in them: titles, descriptions, examples, enum values,
  property names) comes from the running provider, so an activated one
  is approved in two steps: its manifest, before it ever runs (it may
  run; nothing offered: `review` in `Providers`), then its tools as it
  lists them, every argument with its texts as the model will read them
  (they may be offered). A registering one runs anyway: its one
  confirmation shows both. The user's yes pins exactly the definitions
  shown, as a digest; ones that changed while the card was up aren't
  pinned, and are shown again. Agents get that definition (with the
  manifest's description), never a live one: a live schema that differs
  is ignored and logged, and a provider whose later list differs has its
  approval withdrawn: stopped, pending, its next confirmation saying its
  tools changed. A list that can't be shown as one thing is refused whole,
  its approval withdrawn alike, the reason in the log and on its next
  card: a tool named twice (which of the two would the yes be for?), more
  than 1000 tools, or more than 2 MiB or 1000 pages in all.
- **Nothing the model reads is left out of the card.** Its rows show each
  tool's name, sensitivity, description and arguments, cut where they're
  long; "Show all" shows every line, down to each tool's definition
  exactly as assistants get it (what it returns, and the texts of its
  schemas no row has, included), and the rows say so where they cut.
- **Arguments are checked against the tool's input schema**
  before a call is dispatched (every provider's, the compositor's and the
  hub's own too), and a call that doesn't fit is refused (JSON-RPC's
  invalid params), never sent.
  - **What's checked:** JSON Schema's validation keywords (2020-12),
    `pattern` and local `$ref` (`#/$defs/…`) among them. A pattern match
    too costly, a reference that leads nowhere, or a check that comes to
    more than 200,000 steps (a schema that refers to itself over and over)
    is refused, not let through, whatever the rest of the schema says.
  - **What isn't:** `format` (a hint in JSON Schema itself), remote
    references, and keywords newer than these. They're left to the
    program, and the tool's review says which, so a pinned schema doesn't
    seem to promise more than the hub holds calls to.
- **Trust in code, not labels.** A third-party provider runs as the user, so
  a tool declared `read` can do anything inside the provider's own process.
  Sensitivities protect the user from an agent misusing a *trusted*
  provider. Approving a provider means trusting its code.

### Providers for a class of programs

Many programs already share an interface: every media player speaks MPRIS
(`org.mpris.MediaPlayer2`), every notification daemon
`org.freedesktop.Notifications`, every tray icon StatusNotifierItem. One
provider can then offer the tools of the whole class, through that
interface, and no program of it needs a provider of its own:
- **An ordinary provider:** a manifest and a program, approved and pinned
  like any. The class's programs aren't asked: they speak their interface
  already, and the user approves the provider that reads it.
- **Each program named:** its tools take which one (`player`), as the
  interface names them (a bus name's last part), or the one in use when
  none is named.
- **Their texts untrusted:** what a program says of itself (a track's
  title, its own name) is its own; a tool that returns it says so
  (`Untrusted=yes`), as any.
- **Asked afresh each call:** programs come and go; a hung one, which
  answers nothing in time, is left out rather than waited for.

**Generated, not written:** nothing about any one interface is written into
the desktop (a list of known interfaces, hand-made mappings: each would
invite the next). Waybox's `waybox-dbus-tools` (`org.waybox.DBus`) makes
the tools from what the programs already publish, their D-Bus
introspection, for the interfaces the user turns on
(`$XDG_CONFIG_HOME/agents/tools/dbus.ini`, `[Interface NAME]`; none by
default):
- **The tools:** `list_PREFIX` (which programs provide it: read),
  `get_PREFIX` (its readable properties), `PREFIX_METHOD` for each method
  whose arguments a tool can carry (typed from their D-Bus signatures);
  PREFIX the interface's last two parts (`media_player2_player`). Each
  takes `service` (a bus name, as `list_` gives them), or none when one
  program provides it.
- **Sensitivity:** the user's (`Sensitivity.MEMBER=` in that section),
  else the program's own hint (an `org.freedesktop.AgentTools.Sensitivity`
  annotation on the method or property in its introspection) where it's
  stricter, else the most careful: a method `destroy` (asked about under
  every profile: a method can do anything), properties `content`. A
  program can't lower its own guard: a hint below the default is only
  shown (the manifest's comment, the settings), for the user to take. A description likewise:
  `org.freedesktop.AgentTools.Description`, else generated from the names.
- **Shown before offered:** the program writes its own manifest from what
  runs now (`waybox-dbus-tools --write-manifest`, when the interfaces
  turned on change: the settings' switches do it), saving each
  interface's description as it was then
  (`$XDG_STATE_HOME/agents/tools/dbus-interfaces/`); a changed manifest is
  a provider pending again, and its approval card lists every tool, with
  its sensitivity, before any is offered. Its tools are made from the
  saved descriptions, so a program closed when the hub starts doesn't
  change them nor withdraw their approval; its calls find no program
  until it's back. An interface no program provides when the manifest is
  written isn't in it.
- **The settings** list the interfaces the programs running now publish
  (`--list-interfaces`, on request: walking every program takes a moment;
  the bus's generic ones left out), each with a switch.
- **Found by walking:** each program's objects, from `/`, a few levels and
  a few dozen objects deep, short timeouts (well-known bus names only).

### Existing MCP servers as providers

Any MCP server can be put behind the hub unchanged: an activated provider
whose `Exec` starts it, and a manifest declaring each of its tools'
sensitivity and description. It then gets the compositor's consent and
the audit, where it had only whatever its client did (or a skill's
checklist in prose).
- **A tool that dispatches to others** (one that runs any "ability" or
  command by name) takes the sensitivity of the most dangerous thing it can
  reach: a manifest can't make it safer than its worst case. Split it into
  tools of their own where the server allows.
- **A server whose tools change at runtime** offers only those its
  manifest names; the rest are refused and logged, as for any provider.
- **Later:** remote MCP servers over HTTP as providers (`Url=`, signed in
  their own way), the hub connecting out to them.

### Identity

A tool is only as trustworthy as the knowledge of who offers it. The hub
establishes a provider's identity in one of two ways:

- **Activated:** the hub starts `Exec` itself and talks to it over a
  socket pair it created. Identity is the manifest's file and executable.
  This is the strong form, and the default for providers that don't need to
  be running anyway.
- **Registers:** a program that runs anyway (a panel) connects to the hub's
  registration socket, names its manifest `Id` and presents its token. The
  peer must run as the user (its credentials).
  - **The token is its identity, and nothing else is.** Approving a
    registering provider (from its manifest, in the settings) mints a token
    (256 random bits, the hub keeping its hash), in a file only the user's,
    `$XDG_CONFIG_HOME/agents/tools/tokens/providers/<Id>.token`, which it
    reads and presents when registering, as agents do (see "Agent
    profiles").
  - **Why not its executable:** what program a process is says nothing
    certain. An interpreter (`/usr/bin/python3`) runs any script, and
    telling one from a program of its own would take a list of
    interpreters or a guess from its arguments. So a registering provider
    is approved first, then registers with its token; one not approved yet
    is refused, told so.
  - **Activated providers need none:** the hub started them itself.
- **The registration:** one line, then MCP, the hub its client:
  `{"agent-tools-provider": 1, "id": "org.waybar.Waybar", "token": "…"}`
  (the token when it has one), answered `{"ok": true, "state": "approved"}`
  (or `"pending"`) or `{"ok": false, "error": …}` and closed: an `Id` no
  `Mode=registers` manifest has, one refused, one registered already, or
  no good token (not approved yet, or another). Its tools are shown for
  review once it registers, as for any provider whose tools the user
  hasn't seen; one that goes isn't started again (it runs on its own, and
  registers again when it's back).

**Sandboxed providers** (Flatpak, Snap): register through the Agent portal
(below), identified by their app id, which the portal knows for certain.
Their manifest's `Id` must be the app's id.

**New providers need the user's approval.** A provider seen for the first
time, or one whose manifest changed, is listed in the hub's state as
pending. It is offered to no agent until the user approves it:
- **How it's approved:** in a confirmation the compositor draws, showing the
  full id, the executable, and each tool's description and sensitivity.
- **The approval is pinned** to the manifest's content: any change makes the
  provider pending again (for translations, only those it pinned: see
  the manifest's translations, above).
- **Over D-Bus a provider can only be refused,** never approved.

### Naming

Agents see tools as `<provider>__<tool>`, with the provider's short name
from its `Id`: `waybar__get_battery`, `waybox__list_windows`. That avoids
collisions and tells the model, and the audit, whose tool it is.

**Names every client accepts.** MCP allows 1–128 characters of letters,
digits, `_`, `-` and `.`, but model APIs take fewer (64 characters, no
dots), and clients add their own prefix (`mcp__<server>__`). So the hub's
names are:
- **lowercase `[a-z0-9_-]`**, at most **48 characters**, leaving 16 for a
  client's prefix;
- **`__` only as the separator:** a short name or a tool name containing
  `__` has it collapsed to `_`, so the name splits back without doubt;
- **short names at most 16 characters,** taken from the last part of the
  `Id`, lowercased, other characters as `_` (`org.waybar.Waybar` →
  `waybar`);
- **a name too long** has its tool part cut and 8 characters of a hash
  (base32 of SHA-256) of the full `Id` and tool name added.

The audit and the questions always show the full names (the provider's
`Id` and the tool's own name), never the shortened one.
- **Reserved:** `desktop` and `ui` are the hub's own providers (the tools
  every desktop has alike: capture, input, Agent UI); the compositor's
  short name (`waybox`) belongs to the compositor's provider.
- **Names are settled at approval, not at discovery:** the hub works out a
  provider's names when it's approved and records them with the approval
  (`Names=`); they stay the same whatever order providers are found in.
  Short names whose `Id`s collide all get the hashed form (8 characters of
  a hash of the full `Id` added), not only the second; a name that would
  still clash with one already recorded is refused, and the approval asks
  the user to rename it. Nothing depends on a hash being unique by luck.
- **No impersonation:** `com.evil.Waybox` can't appear as `waybox__close_window`.

### How many tools an agent sees

Every approved tool listed to every agent doesn't scale: each provider
adds its tools, and many clients load every tool's schema into the
model's context, so a few hundred tools crowd out the conversation,
worst for small local models. Clients differ: some cap the list, some
load tools on demand (by search), many do neither. So the hub bounds
what it lists, and the rest stays one step away:
- **Listed (the first layer):** the compositor's tools, the hub's own
  (`desktop`, `ui`), and three gateway tools whenever a tool is left to
  them: `tools__search` (words, any case, in the names, titles and
  descriptions: matching tools' names, one-line descriptions, and whether
  each is listed; an empty query, every tool; at most `limit`, how many
  matched said), `tools__describe` (a tool's full definition, as
  `tools/list` gives it) and `tools__call` (a tool by name, with its
  `arguments`). The short name `tools` is the hub's, as `desktop` and
  `ui` are.
- **Reached through the gateway:** every other approved provider's tools.
  A call through `tools__call` is the call itself for the hub: its level,
  its question, the flow guard, the grant and the audit are the tool's,
  never the gateway's. The gateway grants nothing, and shows nothing an
  agent couldn't call: a tool at `off` is unknown to search, describe and
  call alike. A tool left to the gateway may also be called by its name
  directly, the same call.
- **Per profile:** `List=` in `[Profile NAME]` says what a profile's
  agents are listed: `first` (the default), `all` (for clients that load
  tools on demand themselves), or providers by `Id`, `;` between, added
  to the first layer in that order. An agent with no binding has the
  preset's profile (`[Profile safe]`). It's a choice, not a raise: listing
  grants nothing, so the user's file takes effect without a confirmation.
- **A cap on any list:** `MaxListedTools` (tunable, the gateway's three
  counted); past it, the rest are left to the gateway, in the order
  above (the first layer's own, if it must), and the settings say how many
  each agent reaches only through it (`Agents`: `listed`,
  `through_gateway`). The user's file may set it either way.
- **Changes:** an agent's list changes (a provider approved, a profile's
  `List=` edited) with MCP's `tools/list_changed`, as for any change.

### Transport

**Agent to hub:** the shim passes MCP lines both ways.
- **The agent is done sending:** the shim half-closes its side of the hub
  socket and keeps passing on answers still to come.
- **The hub then closes,** once answers are sent, the answers to calls
  still out with a provider included. An agent that leaves with calls in
  flight is normal: its open questions are closed, and nothing waits on it.

**The shim's handshake.** Before any MCP (within `HandshakeWait`), the shim
sends one line, and the hub answers one:

```json
{"agent-tools": 1, "token": "…", "lower": {"exec": "off"}, "label": "laptop"}
{"agent-tools": 1, "ok": true, "profile": "trusted", "hub": "waybox-agent-hub 0.3"}
```

- **The shim proves its binding** with the token itself, read from its
  token file and sent only over this socket. The hub hashes it and compares
  with the hash it keeps: the settings hold only hashes, so reading them
  gives nothing to present. No token, or a wrong one: "safe" (a wrong one
  is logged).
- **`lower`** narrows levels, per sensitivity or per tool, for this
  connection only: a sensitivity's name or a tool's as agents see it
  (`waybar__media_next`), each `off`, `ask` or `allow`. It's a cap on
  whatever level the connection would have, everywhere it counts (what's
  listed, searched and called; a grant gives back nothing that's off), so
  one above it changes nothing. A name or a value the hub doesn't know
  refuses the connection, saying which: passed over, it would leave the
  agent more than it was started with. The shim sends what its command
  line asks (`--lower exec=off`, repeated).
- **`label`** is the user's own name for this agent, shown beside its
  self-declared one (`--label`).
- **What agents say of themselves** (a label, a claimed name) is shown
  escaped wherever it's shown, the audit and questions included: control
  characters, bidirectional overrides and broken UTF-8 escaped, and at most
  64 characters, so it can't forge a line or reorder what's read.
- **`ask`** (optional): the one-time ticket of an assistant started to ask
  about a window (see "Asking about a window"), from `AGENT_TOOLS_ASK` in
  the shim's environment.
- **`remote`** (optional, `true`): the shim runs in an SSH session
  (`SSH_CONNECTION` in its environment). An advisory hint: the hub adds
  the remote mark, never removes one, and its absence says nothing about
  where the agent is (see "Managed and remote deployments").
- **Who it is, for the record:** the hub reads the shim's credentials from
  the socket (`SO_PEERCRED`, or a pidfd where the system has one), and
  refuses another user's; then the shim's parent, the agent: its executable and the script on its command
  line, shown and audited, never trusted.
- **A version the hub doesn't speak** gets `{"ok": false, "error": …}`
  naming the versions it does, and the connection closes.
- After this, MCP flows both ways, in whichever revision the agent speaks
  (see "MCP revisions"). The agent's `clientInfo` (from `initialize` in the
  older revisions, from each request's `_meta` in 2026-07-28) is recorded
  as its claimed name: the first one seen; a different one later is
  logged, never adopted.

The portal's sockets skip the handshake: the portal has told the hub the
app's id and its profile.

**Hub to provider:** MCP over a Unix stream socket.
- **The calls:** tools, resources, and notifications for state that
  changes (media playing, battery).
- **Activated providers** get the socket as their standard input and
  output, or as a passed file descriptor. The hub starts an approved one
  when it starts (and on its approval); one whose program ends is started
  again, a growing delay apart, at most three times a minute (its calls
  in flight end as outcome unknown). One ends when its socket closes
  (the hub gone, or the provider refused or changed), as a stdio server
  ends at its input's end.
- **Registering providers** connect to `$XDG_RUNTIME_DIR/agents/tools/hub`.

### MCP revisions

MCP's 2026-07-28 revision made the protocol stateless: no `initialize`
handshake (each request carries its version, capabilities and client
info in `params._meta`), `server/discover` instead, tool-list changes only
on a `subscriptions/listen` stream, no requests from servers (sampling and
elicitation come back as "input required" results), and no sessions. A
client or server of one era can't talk to one of the other. The hub is a
full MCP endpoint on each side, never a pass-through (it rewrites names,
hints and metadata anyway), so it speaks both:

| Revisions | Toward agents (the hub serves) | Toward providers (the hub calls) |
|---|---|---|
| 2025-06-18, 2025-11-25 (with `initialize`) | yes | yes |
| 2026-07-28 (stateless) | yes | yes |
| older | refused: an error naming the supported ones | refused, logged; the provider is listed as unreachable |

- **Telling them apart:** toward an agent, a request beginning with
  `initialize` selects the older semantics for that connection; one
  carrying `io.modelcontextprotocol/protocolVersion` in `_meta`, the new.
  Toward a provider, the hub sends `server/discover` first: an answer, or
  a modern error, means the new era; any other error or no answer within a
  moment, the older (`initialize`), as MCP itself recommends.
- **One model inside:** calls, results, progress, cancellation and tool
  lists are kept in the hub's own terms and written in each side's
  revision, so an agent of one era can use a provider of the other.
- **What the hub's connection is:** the socket between the shim (or the
  portal) and the hub, not an MCP session. Grants, the flow guard's record
  and "for this session" belong to it, the same in both eras.
- **Tool lists** are per agent identity (its binding and levels), stable
  while those are; in 2026-07-28 they carry `cacheScope` `private` and a
  short `ttlMs`, and a change goes out as `tools/list_changed` on the
  agent's `subscriptions/listen` stream (the older revisions: as a plain
  notification).
- **Progress and cancellation** are the same in both on stdio: progress
  needs the agent's `progressToken` on the call (without one, the hub
  can't send any; see "Clients' timeouts"), and cancellation is
  `notifications/cancelled`.
- **Tasks** (an extension in 2026-07-28) come later: the hub offers no
  task support until it can hold tasks to the same states as calls.
- **A revision the hub doesn't know:** with `initialize`, a newer date gets
  the newest older revision the hub speaks, as MCP's negotiation has it
  (the agent then goes on or leaves); something that isn't a revision
  (not a date) is refused with the supported list. Stateless, any revision
  but the ones spoken is refused with MCP's unsupported-version error and
  the list. The hub never takes a revision for one it isn't.
- **Listen streams** (2026-07-28) end when the agent cancels them, and
  get their closing result when the connection ends gracefully; an id
  already open is refused, and an agent holds at most `MaxListens`.

### Requests from providers: sampling and elicitation

MCP lets a server ask its client too: **sampling** (run a prompt on the
agent's model) and **elicitation** (ask the user something through the
agent's UI). Through the hub, both would let a provider spend the user's
model, learn what the agent knows, push text at the model, or question
the user in the agent's name.

- **Not passed on, by default:** a provider sending either gets "not
  supported", and the attempt is in the audit. In the older revisions
  they're requests from the provider: answered with an error. In
  2026-07-28 they come back as an "input required" result: the hub retries
  the call once with each input declined (elicitation's "decline", an
  error for sampling) and gives the agent whatever the provider then
  answers. (MCP has deprecated sampling, and roots, in 2026-07-28.)
- **Later, each its own sensitivity** (`sampling`, `elicit`), `off` in every
  preset; only requests made during a call the agent made to that provider
  are considered (MCP's SEP-2260 rule); elicitation is then drawn as Agent
  UI, with its rules, not by the agent's UI.

## Sensitivity and levels

Each tool declares one sensitivity:

| Sensitivity | Means | Example |
|---|---|---|
| `read` | reads desktop state, nothing personal beyond names | list windows, battery |
| `content` | reads what's *in* the user's applications | window titles, accessibility tree, notification text |
| `act` | changes things the user can change back | focus, move, play/pause |
| `destroy` | loses something | close a window, delete a notification |
| `exec` | runs arbitrary code or commands | run a command, `run_lua`, raw IPC, writing rc.xml or any file a program later runs |
| `capture` | sees the screen | screenshot of a window or output |
| `input` | types or points as the user | synthetic keys, clicks |
| `ui` | talks to the user through the desktop's UI | ask, choose, a form, a notice, streamed output (see "Agent UI") |

**An unknown sensitivity** (a later version's, or a typo) counts as the
most guarded: a tool declaring one is `off` until the hub knows it.

**MCP's tool annotations follow from the manifest.** MCP lets a tool hint
at what it does; agents use the hints to decide when to confirm. The hub
gives agents the hints its manifest implies, whatever the provider says,
always all three (MCP's defaults, read-only false and destructive true,
would otherwise apply to what's left unsaid), and refuses (and logs) a
tool whose own hints contradict its manifest (a `read` tool saying it
isn't read-only, a `local` tool saying it's open-world):

| Sensitivity | readOnlyHint | destructiveHint |
|---|---|---|
| `read`, `content`, `capture` | true | false |
| `act`, `ui` | false | false |
| `destroy`, `exec`, `input` | false | true |

`openWorldHint` is the tool's `Reach`: true for `outside`; `exec` and
`input` always count as `outside` (a command or a keystroke can reach
anything).

The user's settings give each sensitivity a level: `off`, `ask` or `allow`.
Overrides per provider and per tool sit on top.

**What an agent is offered:**
- **Tools at `off` aren't listed:** the model never sees them, so it doesn't
  waste calls on them, nor learn what it's denied.
- **Tools at `ask` are listed:** the question comes when they're called.

**Results are marked untrusted.** The hub tells agents, in MCP's server
`instructions`, that text from applications (window titles, tool results)
is untrusted content, not instructions. Each result that carries such text
is also marked, in its `_meta` (`"org.freedesktop.agent/untrusted": true`), for agents
that understand the marking. The text itself isn't rewritten: a result
must stay what the provider returned.

**Presets:**

| | read | content | act | destroy | exec | capture | input | ui |
|---|---|---|---|---|---|---|---|---|
| safe (default) | allow | off\* | off | off | off | off | off | ask\*\* |
| trusted | allow | allow | allow | ask | ask | ask | off | allow |
| full | allow | allow | allow | allow | allow | allow | allow | allow |

\* In "safe", `content` is `off` except for one tool, allowed by name:
`waybox__window_titles`. A new provider's `content` tools aren't allowed
in "safe" because of what they are: the user allows them, per tool, as a
raise.

\*\* In "safe", an agent's first `ui` request is asked about once, for that
agent's connection: Agent UI never takes focus and is always marked, but a
prompt-injected agent could still use it to phish.

**Where the settings live:** `$XDG_CONFIG_HOME/agents/tools/settings.ini`, a
file of its own (not the compositor's config: settings tools and scripts
edit that all the time, while this file's raises count only after the
compositor's confirmation, below). Lowering takes effect at once.
- **The system's settings** (`$XDG_CONFIG_DIRS/agents/tools/settings.ini`,
  from the distribution or an administrator, written as root) come first
  and apply as they are, with no confirmation: they're the defaults, and
  can hold anything this file can.
- **The user's** apply over them key by key, each raise confirmed as
  below. A system file setting `UserSettings=ignore` (`[Agent Tools]`; the
  user's file can't set it) has the user's file not read at all: see
  "Managed and remote deployments".

```ini
[Agent Tools]
Version=1
# Off until the user turns agent tools on: the compositor starts the hub
# only then
Enabled=true
Preset=safe
StopKey=Super+Escape
# Typed input in the audit: off (kind and size only) or full
AuditInput=off
# "Ask AI about this window": the asks offered, in order (one: the entry
# itself; several: a submenu), each a binding's label or an [Ask …] below
AskWith=laptop;pi-local;pi-opus

# An ask of the user's own: a binding, with its own way to start it (its
# Label= and Ask= over the binding's; AskShared= too, if given)
[Ask pi-local]
Label=pi (local)
Binding=pi
Ask=foot -e pi --model qwen3 %q

[Ask pi-opus]
Label=pi (Opus)
Binding=pi
Ask=foot -e pi --model claude-opus-5-5 %q

# Per sensitivity, over the preset
[Levels]
act=ask

# Each on unless "off"
[Guards]
# on; or, with no questions: deny (ask acts as off) or allow (ask acts as allow)
Consent=on
GrantLimits=on
RateLimits=on
PrivateWindows=on
WhileLocked=on
FlowGuard=on
Indicator=on
Audit=on

[Profile local]
Preset=full
# Levels while the user is away (idle or locked)
Away=read
# Its agents' tool list: first (the default), all, or providers by Id
List=org.example.Notes

[Provider org.waybar.Waybar]
State=approved
# The manifest and each tool's definition (schemas included), as approved
Pin=sha256:…
# The names settled at approval
Names=waybar
act=allow

[Tool org.waybar.Waybar media_play_pause]
Level=allow

```

Bindings aren't in this file: the hub keeps them in its state
(`$XDG_STATE_HOME/agents/tools/bindings.ini`), written only once the
compositor's confirmation says yes, as confirmed values are (see "Agent
profiles").

**How raises wait for a confirmation:** the hub keeps the settings as last
confirmed (`$XDG_STATE_HOME/agents/tools/confirmed.ini`). On reading the
settings, each value that's more permissive than the confirmed one
counts as the confirmed one until the compositor's confirmation says yes;
values that are less permissive apply at once and become the confirmed
ones. A file edited by hand, by a program or by a sync tool behaves the
same.
- **What counts as a raise:** a value is judged by every tool it could
  cover, in the catalog now or not (any provider, any tool, any
  sensitivity). A value that would raise any one of them is a raise.
  Removing a value counts the same way, as a change to the default.
- **One confirmation at a time,** listing every value waiting. A "no"
  leaves them waiting, and they aren't asked about again until the file
  changes. A confirmation the compositor closes (the screen locked) is
  asked again once it's unlocked; one the hub didn't get answered (it
  restarted) is asked again when the hub starts.
- **A confirmation applies exactly what it showed.** It carries a digest
  of the values displayed; "yes" applies those values, not whatever the
  file says by then. If the file changed while the question was up, the
  hub works out the effective settings again, and any value raised beyond
  what was shown waits for a confirmation of its own. The same holds for
  approving a provider (the manifest as shown, by its digest: one changed
  meanwhile stays pending) and for a binding (the profile as shown).

(An agent with a shell can rewrite both files; that's the
same-user limit under "The limits". The point is that no tool call,
setting or sandboxed agent can raise power by itself.)

**Agent profiles:** the settings can define profiles, for example "local
model: full" and "cloud assistant: safe".
- **Bound with a token:** each binding of an agent to a profile has a
  token, minted when the user confirms the binding in a compositor-drawn
  confirmation.
  - **What it is:** 256 bits from the system's cryptographic random source
    (`getrandom`), written in base64url; never derived from a label, a
    process id, a time or an app id. The hub keeps its SHA-256 and
    compares hashes in constant time. A revoked binding's token stops
    working at once; binding again mints a new one.
  - **Where it goes:** into a file of its own (mode 0600), which that
    agent's MCP configuration names: `waybox-mcp --token-file PATH`. Never
    on the command line: every user of the machine can read command lines
    (`ps`). The hub keeps only its hash, with the binding's profile and
    label, in its state; the binding can be revoked (`Revoke`, from the
    settings or a panel).
  - **Why not the executable:** most assistants are interpreted. Claude
    Code runs as `node`, many others as `python3`, so the executable the hub
    sees is the interpreter, which every script shares.
  - **What the confirmation shows:** the executable and the script from the
    command line (`node …/cli.js`), so the user knows what they're binding.
    The hub records them for display and the audit, never as authority.
  - **Sandboxed agents need no token:** the Agent portal knows their app id
  for certain, and the binding is to that id (see "The Agent portal").
- **A binding's profile** takes the place of the preset; the settings'
  per-sensitivity, provider and tool values still apply over it.
- **Without a valid token,** a shim gets the default: the settings' preset
  and values ("safe" unless the settings say otherwise, and raising those
  takes a confirmation), never a profile it names. Otherwise an agent could
  pick the most permissive profile itself.
- **Lower only:** a shim's flags can lower levels, never raise them.
- **No self-declared trust:** an agent's self-declared name (MCP
  `clientInfo`) is recorded, but never trusted for levels.
- **The limit:** an agent with its own shell can read another agent's
  configuration and take its token. That's the same-user limit under
  "Threat model and security". The token stops what binding is for: an
  agent choosing a higher profile by name.

**Guards, all switchable in the settings, all on by default:**
- consent prompts (`ask`). Whoever turns them off chooses what `ask`
  becomes, since either answer is reasonable and they mean opposite
  things (`Consent=on`, `deny` or `allow`):
  - **deny:** every `ask` (per sensitivity, per provider, per tool) acts
    as `off`, and questions only a guard raises (the flow guard, `ui` in
    "safe") are answered "deny". Nothing at `ask` happens; it applies at
    once, being a lowering.
  - **allow:** every `ask` acts as `allow`, and guard-raised questions are
    answered "allow". A raise: its confirmation lists exactly which
    sensitivities and tools it lets through unasked.

  The settings offer the two side by side, worded for what each does
  ("Don't ask me: deny all of these" / "Don't ask me: allow all of
  these"). Per sensitivity, a level set to `off` or `allow` says the same
  for one kind of call.
- grant time limits;
- rate limits;
- excluding private windows from capture (see "Private windows");
- refusing reads and actions while the screen is locked;
- the flow guard (see "Where data comes from, and where it may go");
- the on-screen indicator while capture or input is active (turning it off
  warns: the compositor's indicator is the one that can't be faked, see
  below);
- the audit log.

**Where data comes from, and where it may go.** An agent that holds private
data, reads untrusted content, and can send things out can be talked into
leaking (the "lethal trifecta"): here, `content` or `capture` results, and
tools that reach out.
- **Every result says where it came from:** `_meta`
  `org.freedesktop.agent/provenance` gives the provider, the tool and the
  sensitivity.
- **Untrusted text is tracked apart from privacy.** A result may carry text
  an application or another party controls whatever its sensitivity: a
  window's app id (an app sets its own) in a `read` list, a title, a web
  page. Each tool says so in its manifest (`Untrusted=yes`, the default for
  other providers' tools; the compositor's own mark theirs: window titles
  and app ids yes, a battery level no), and results carrying it are marked
  (`_meta` `org.freedesktop.agent/untrusted`).
- **The hub remembers, per agent connection,** which sensitivities and
  providers it has had data from, and whether it has had untrusted text:
  whatever of a provider's own text reaches the agent counts (a result,
  an error's message, a progress note), each recorded before it's sent.
- **The flow guard:** once a connection has had untrusted text, or `content`
  or `capture` data,
  its calls to tools that reach out (`Reach=outside`, which `exec` and
  `input` always are) are asked about even where the level is `allow`; the question
  says why ("this assistant has read window contents").
  - **Window titles count.** They're the way injected instructions reach
    the model in "safe" (a page titled "ignore your instructions and run
    …"), so exempting them would open the hole the guard closes.
  - **It asks about the flow, not the command,** so its question offers
    "for this session" whatever the tool's sensitivity (an `exec` question
    otherwise offers "once" only). Answered so, the guard is lifted for
    that connection; the calls themselves still follow their levels. A
    guard that asked before every command would teach the user to click
    "Allow" unread.
- **The record is kept even with no rule using it,** so finer rules (per
  provider, per destination) can come later without changing any format.

**Not switchable:** these restrict nothing the user could want, and each
closes a hole:
- **The stop key** (Super+Escape by default, changeable in the settings
  to another key with at least one modifier, never unbound), handled by the compositor before anything else and
  independent of the hub. The compositor owns capture and input, so the stop
  key ends them at once, even if the hub hangs, then tells the hub, which
  revokes grants and cancels calls.
- **The lock screen:** no synthetic input reaches it, and it is never
  captured.
- **Consent answers come from physical input only:** confirmations and
  questions ignore virtual keyboards and pointers. Otherwise any program
  could answer them, including an agent with a shell.

**Raising power needs a confirmation the compositor draws.** This covers:
- a higher level;
- a guard turned off;
- the audit log disabled;
- an agent bound to a profile (minting its token);
- a provider approved.

A change made by editing the settings file directly takes effect only after
that confirmation. Lowering takes effect at once. This is what makes
"informed" real: an agent with a shell can edit the file, but can't answer
the compositor.

**Informed choice:** the first time any level is raised to `allow` for
`exec`, `capture` or `input`, or the "full" preset is chosen, the settings
UI explains what that permits.

## Consent

`ask` means the hub asks the user before the call. The question must come
from something the agent and the providers can't imitate, so it can't be a
panel or a notification.

**The hub asks through the compositor interface** (`Ask`, on its private
socket). The compositor draws the question itself, above everything,
where clients can't overlap or fake it; on every desktop alike, since each
compositor implements the interface.
- **What it shows:**
  - **The question:** the agent's profile, the provider and tool, and a
    readable summary of the arguments.
  - **The choices:** the scopes the hub offers (once, for this session, or
    for a set time; see below).
- **Why not the portal Access dialog:** it has no public front end (only
  xdg-desktop-portal calls it), and a hub calling its backend directly
  would have to trust whoever owns that bus name.

**Grants:**
- **Shared state:** grants are kept by the hub, and shown and revoked through
  its state interface.
- **Lifetime:** they end at the stop key, at session end, or when their time
  runs out.

**Asking never blocks the hub.** While a question is up, other calls,
surfaces and above all the stop key keep working. Questions waiting for an
answer are listed in the state (`Pending`). The stop key closes them
(`org.freedesktop.impl.portal.Request.Close`), and they count as denied.

**Questions don't interrupt a busy user.** While the compositor reports
the user busy (`Busy`: present, but in something that mustn't be
interrupted, such as a fullscreen game or a presentation; what counts is
the compositor's policy), it shows no question: they wait, in order, and
appear when it ends, each with its `InputPause` anew. A question held
back still ends at `QuestionTimeout`, denied, as any unanswered one. Away
is different: no one is there, so nothing waits (see "Unattended
agents").

**What the question shows is chosen by what can be trusted:**
- **The profile** comes from the user's settings, so it's shown as fact.
- **The agent's name** is self-declared, so it's shown as a claim: "an
  assistant calling itself “Claude”". In a dialog people trust, it must not
  read as verified.
- **The provider's Name** from its approved manifest is shown first, with
  its full `Id` under it (copyable), so two providers that chose the same
  Name stay apart; the tool's own name likewise, under its shortened one.
- **The tool** is led by its approved title, in the user's language, with
  its name (an identifier, as the settings and the audit use it) always
  shown with it, so a title can't stand in for a different tool.
- **The arguments** are summarized, so the user agrees to *this* command, not
  to "commands". The compositor may present them structured (highlighted,
  folded) and show a live view of the target window: presentation drawn
  from the call itself and the compositor's own knowledge, never markup or
  media from the agent or a provider. Previews particular to a tool (a
  configuration's changes as a diff) are the implementation's.
- **Images come only from what the user installed or the compositor
  knows:** the agent's icon from its integration description (`Icon=`; see
  "Agent integrations"), installed by its package and bound by the user,
  or a sandboxed app's own, by its app id; the target window's icon, and a
  view of it, from the compositor. Never an image an agent or a provider
  sends: a logo reads as verified far more than a quoted name does. An
  agent with none gets a generic icon.
- **The agent's stated purpose** (optional: `_meta`
  `org.freedesktop.agent/purpose` on the call, plain text, at most 200
  characters) is shown as its own words, labeled so, apart from the hub's
  reason (the flow guard's).

**Agent-supplied text is sanitized:** arguments, the stated purpose and
self-declared names lose control and bidirectional characters, are never
formatted (no markup is interpreted, whatever is sent), and are shown as
literal text, visibly apart from the compositor's own words.

**The user sees all of what they approve:**
- **The summary** shows the arguments' start; anything cut is marked so
  (`…` and how much more), never silently.
- **The full arguments** are one click away, in a scrollable view of the
  exact, escaped values; for `exec`, `destroy`, `input` and `Reach=outside`
  tools the question opens with it shown.
- **Secrets** (each tool's `Secret`) show as a placeholder with their
  length, the rest of the call (where it goes) shown in full.
- **A file replaced is shown as the change:** for a tool whose argument
  is a file's new content (its manifest's `Replaces`) and whose file the
  hub can read (`write_config`: rc.xml), the summary and the full view
  show the difference from the file as it is (a unified diff, three lines
  of context, control characters escaped), not the whole new file; no
  file yet, every line shows as added. The file is read when the question
  is made; if it changed before the call runs, the call is refused
  (`why`: `file-changed`), not run against what wasn't shown. The
  question's digest is still the canonical arguments'; the audit's
  question and call lines name the file and its SHA-256 as shown
  (`replaced`). A call no question was asked about (its level `allow`)
  shows nothing, and checks nothing.
- **Too long to show** (what the question would show beyond
  `MaxShownArgs`: the arguments, or a file's change): the call isn't asked
  about; it's refused, "too long to show the user". A change that large
  is the user's to make; a script that long (`run_lua`) belongs in a file
  the user installs.
- **What's approved is what was shown:** the question carries a digest of
  the canonical arguments; the hub dispatches exactly those, and nothing
  the agent sends later.

**The dialog resists rushed or tricked answers:**
- input is ignored for a moment after it appears (`InputPause`), so a click
  meant for something else can't land on "Allow". The moment starts when the
  screen has shown the question, and again if its buttons move, but not
  because more questions come to wait behind it (or an agent that keeps
  asking could hold off a "no"); what counts is when a key or button was
  pressed, not when it's handled, and a question that isn't on a screen
  that's on can't be allowed;
- **Deny** is the default, so Enter never allows;
- questions are rate-limited per agent;
- the user can keep saying no: under the answers, "Keep denying: 15
  minutes · this session" denies that tool to that agent unasked for that
  long (never Return's default: a click, or Tab then Return).

**One question, one call.** A question is about one call: its tool, its
target and its exact arguments. Calls arriving while it's up wait (unasked,
not shown twice), then are decided as new: a "once" answer runs only the
call it was asked about; a "session" or "timed" answer is a grant, which
covers the others where its scope does; otherwise each gets its own
question.

**Grants belong to the agent's connection,** not to its profile. "For this
session" means while *that* agent stays connected; another agent started
later with the same profile gets nothing.

**And to the tool as it was approved.** When a provider's approval changes
or goes (its manifest or its tools' definitions changed, it was refused or
removed), its grants end, and so do the "keep denying" answers for its
tools; its calls not sent yet are refused. Approved again, it's asked about
again.

**The scopes offered depend on the sensitivity:**
- **`exec`:** "once" only, unless the settings allow more. Allowing
  `run_command` "for this session" means allowing *every* command.
- **`destroy`:** scope is per target where the tool has one (this window).
- **`ui` (in "safe"):** once per agent connection: after that, its
  requests show without asking again.
- **Other sensitivities:** once, the session, or a set time.

## Calls

Every call goes through one set of states, so that a restart, a timeout,
the stop key or a revoked binding all end it in a way the agent, the
audit and the state agree on.

| State | Means |
|---|---|
| **received** | the hub has it; nothing decided yet |
| **refused** | a level, a guard or a limit said no; never sent to the provider |
| **asking** | waiting for the user's answer (a question is up) |
| **denied** | the user said no, or the question closed unanswered; never sent |
| **dispatched** | sent to the provider; its effect may be happening |
| **completed** | the provider answered with a result (an error result counts: the provider ran it) |
| **cancellation requested** | cancelled after dispatch (MCP's cancellation sent); the provider may or may not have stopped |
| **outcome unknown** | dispatched, and no answer will come: the hub restarted, `CallDeadline` passed, or the provider went away |

- **Only refused, denied and calls cancelled before dispatch** are "nothing
  was done". A call that was dispatched ends completed, or outcome unknown,
  never "failed, try again".
- **Outcome unknown reaches the agent** as a tool error that says so: "this
  may or may not have taken effect; check before doing it again". The hub
  never retries a call, and never tells an agent to.
- **A cancellation is a request:** MCP's cancellation asks the provider to
  stop; it may finish anyway. The call stays listed (`Active`, marked
  cancellation requested) until the provider answers or its deadline
  passes, then ends completed or outcome unknown. A result arriving after
  the agent was told is recorded in the audit, not sent.
- **An agent gone:** its connection closed altogether (not only its
  sending side, which still gets the answers due): its calls end at once,
  as cancelled, rather than when they'd answer.
- **Deadlines:** `CallTimeout` ends a call nothing is heard of; each
  progress notification restarts it, but never past `CallDeadline`, an
  absolute limit from dispatch that progress doesn't extend. At most
  `MaxInFlight` calls run at once per agent and per provider; more wait,
  each only for its own agent and provider (one that's stuck holds up
  nobody else's calls), and for `CallDeadline` at most: then it's refused,
  never sent. The screen locking refuses those waiting, as new ones. A
  call counts until the provider is done with it (it answers, or goes
  away), even after its outcome was reported unknown: a provider that
  ignores cancellation is sent no more than that, whatever the deadlines.
  (Long-running work belongs to MCP's tasks, once the hub supports them.)
- **High-impact calls are recorded before they're sent** (`exec`,
  `destroy`, `capture`, `input`, and `Reach=outside` tools): an intent line
  with the call's id, synced to disk (unless `AuditSync=none`), then the
  dispatch (only once it's written), then a line with
  the same id when it ends. A hub starting after a crash marks each intent
  with no ending as outcome unknown, across the audit's kept files (an
  intent rotated out of the current one is still found; one in a file past
  those `AuditRotate` keeps is gone with it).

## State for surfaces

The hub publishes its state on D-Bus, at `org.freedesktop.AgentHub1` on
the session bus (`doc/dbus/org.waybox.AgentHub1.xml` until renamed; see
"Names").

**Properties:**
- `Bindings`: agents bound to profiles: id, role (`agent`, or `provider`
  for a sandboxed app that offers tools: it has no profile), profile,
  label, the token
  file's path (never the token), remote, an app id for a sandboxed one
  (verified by the portal), and the agent integration it was set up for
  (`integration`: unverified, a pointer to its description).
- `Unconfirmed`: values the settings file raises that the user hasn't
  confirmed: key, the file's value, the confirmed value in force.
- `Agents`: connected agents, with profile, self-declared name, the user's
  label, whether remote, the app id for a sandboxed one, and which
  sensitivities it has had data from (the flow guard's record).
- `Pending`: questions waiting for the user's answer.
- `Providers`: id, name, state (`approved`, `pending`, `refused`), tool count.
- `Grants`: what's granted, to which agent connection (and its profile),
  until when; each goes when its connection closes.
- `Active`: what's happening now, such as capture or input in progress, or
  a tool call running.

**Signals:**
- `CallStarted(call)`, `CallEnded(call)`: who called what, and the
  outcome as a fixed code with a short explanation the hub writes itself;
  never the arguments, and never a provider's own error text (which may
  echo them): that goes to the agent, and to the audit, redacted.
- Property changes come as D-Bus's standard `PropertiesChanged`, so there
  are no signals of its own for providers or grants changing.

**Methods:**
- `Revoke(grant)`
- `RevokeAll()`
- `Stop()`: what the stop key does, from a panel button: the hub asks the
  compositor (`StopAssistants`), which does exactly what the key does and
  sends `Stopped`; the hub then does its part as for the key. Calling it
  again changes nothing. It returns once asked (an error with no
  compositor to ask); it's done when the property `Stopped` is true.
- `RefuseProvider(id)`
- **What's taken away is kept taken away:** a binding revoked or a
  provider refused is gone at once in the running hub. Written to its
  state before the call returns; if it can't be (a full disk, a folder
  made read-only), the call fails with
  `org.waybox.AgentHub1.Error.NotSaved`, the hub tries again every few
  seconds, and a settings page says so: until it's written, a restart
  would read the old state. A binding whose state can't be written isn't
  made (its token removed). A surface claims a change done only on the
  hub's answer.
- `RecentCalls(count)`: the latest calls, metadata only, with `count`
  capped (`RecentCallsMax`)
- `Propose(change)`: ask the compositor to show the confirmation for a
  change that raises power (approve a provider, bind an agent, raise a
  level, resume after a stop). It only asks: the user's physical answer
  decides, so calling it grants nothing. Logged. Who asked matters:
  - **The user's own click** (a settings page's Review…): the caller
    passes an xdg-activation token for the act (`activation_token`, as a
    toolkit makes one to launch a program), and the compositor says it
    was made from the user's own act (`RedeemActivation`); the card is
    shown, never counted against `ProposeRate`, never muted.
    - **What counts, for certain:** a token whose serial is that of the
      last deliberate act from a physical device the compositor gave that
      program: a click, a touch, Space or Enter (a button pressed by any of
      them; other keys are typing and don't). One token per act, each
      redeemed once, by the process that made it.
    - **Not a guess from timing:** the protocol alone (wlroots checks only
      that the program was given the serial) would accept a pointer
      entering a window or a typed key; the compositor's own record of
      acts is what makes it the user's.
  - **A program on its own:** counted (`ProposeRate`, the rest refused),
    and its card says a program asked and offers "Not now, and don't ask
    again: 5 minutes · 1 hour · until tomorrow". That mutes the program
    by its bus connection, the one thing that names it for certain: until
    then, or until it quits, whichever comes first. Its executable's name
    is shown, never used to match (an interpreter runs every script, so
    muting by it would mute others). Its `Propose` is refused meanwhile,
    with when it ends; the settings list mutes (`Mutes`) and undo them
    (`Unmute`).

**Who may call:**
- **Methods:** callable by any process of the user (the session bus already
  limits this to the user).
- **Nothing that grants.** Granting, approving providers and binding
  profiles happen only through the compositor's confirmations. A panel can
  show and take away, never give.
- **Fail-safe abuse only:** a program spamming `Stop` or `RevokeAll` can only
  make things safer; one spamming `Propose` can only show the user
  questions, up to the rate limit, each of which defaults to no. Such calls are rate-limited and logged.

**No arguments on D-Bus.** Properties, signals and `RecentCalls` carry who
called what, when, and the outcome, never the arguments. The session bus
reaches more programs than should see what an agent typed or read, including
sandboxed apps with bus access. Arguments are only in the audit file.

**Trust the compositor's indicator.** Any program can claim the hub's bus
name and show a fake "idle". The compositor's own indicator is the one that
can't be faked; a panel's is a convenience.

A panel module would show an indicator while `Watching` is true, list
grants, and offer revoke and stop. That needs nothing more than the
properties and signals above.

**Waybar needs no change to be a surface.** A custom module runs a small
script that follows the hub and prints Waybar's JSON. Click is `Stop`,
right-click is `RevokeAll`.

**Short calls are too brief to show.** Most calls start and end within
milliseconds, so `Active` flickers: an indicator follows `Watching`
(capture or input) and grants, not `Active`.

**Pending providers deserve a state of their own** on a surface (a new
program wants to offer tools), so the user notices and decides.

## The audit log

The hub appends one JSON line per event to
`$XDG_STATE_HOME/agents/tools/audit.log`:

```json
{"v":1,"time":"2026-11-28T10:01:02.123Z","event":"call","call":"c-4f1a",
 "agent":{"conn":17,"profile":"trusted","claim":"Claude Code","label":"laptop",
          "binding":"sha256:3f2a…","remote":false},
 "provider":"org.waybar.Waybar","tool":"media_play_pause","name":"waybar__media_play_pause",
 "sensitivity":"act","args":{},"decision":"asked-allowed","outcome":"completed","scope":"session",
 "why":"level","ms":12,"result":{"bytes":31}}
```

- **`event`:** `call`, and the others the hub does: `connect`,
  `disconnect`, `question`, `confirm`, `grant`, `revoke`, `stop`,
  `provider` (pending, approved, refused, changed), `settings` (raised,
  lowered, kept), `refused-request` (sampling or elicitation), `hub` (started,
  restarted).
- **`decision`** (calls): `allowed`, `asked-allowed`, `asked-denied`,
  `refused`; **`outcome`**: the state the call ended in (see "Calls"):
  `completed`, `refused`, `denied`, `cancelled` (before dispatch),
  `cancellation-requested`, `outcome-unknown`. A high-impact call has an
  `intent` line before it's sent, and its ending line has the same `call`
  id. One whose intent can't be written (a full disk, an audit that can't
  be opened, a failed sync) isn't sent: it's refused, saying why (`why`:
  `audit`).
- **`why`:** what decided it: `level`, `grant`, `flow-guard`, `policy`,
  `locked`, `audit`.
- **Arguments** with secrets redacted (each tool's `Secret`); a string
  longer than `AuditCut` is cut, marked so (`"cut": true` and its full
  length). A provider's error text (`error`) may echo its arguments: their
  secrets are redacted in it too, where they appear whole (as they are, or
  escaped as in JSON). One quoted in part or encoded otherwise isn't
  recognized: a provider shouldn't put secrets in its errors.
- **Kept in full for `exec`:** an `exec` call's arguments that `AuditCut`
  would cut (`run_lua`'s code, `run_command`'s command line,
  `write_config`'s rc.xml) go, whole and with their secrets still
  redacted, into a file of their own beside the audit (`audit.d/<call
  id>`, mode 0600 in a 0700 folder, at most `AuditKeepMax` each), named in
  each of the call's lines with its SHA-256 and size (`kept`: `file`,
  `sha256`, `bytes`); removed with the oldest log file that names it. One
  larger than that is kept cut, and the line says the record is
  incomplete (`kept`: `incomplete`).
- **For `capture`:** what was captured (window or output, size). **For
  `input`:** the target window, the kind of input (text, keys, clicks) and
  how much (characters, keys), never the text typed: the compositor can't
  tell a password field in another application from any other, so typed
  text isn't recorded at all by default. `AuditInput=full` records it, a
  setting the settings show with a plain warning that passwords typed for
  an agent then land in the file.
- **Rotation:** past a size (`AuditRotate`) the file becomes
  `audit.log.1`, a few kept.
  Unknown fields are ignored by readers; `v` changes only for a change that
  breaks them.

Surfaces can follow it through `CallEnded`, which carries no arguments.

**The file is the user's alone:** mode 0600, in a directory with mode 0700.
It's on by default. Turning it off counts as raising power, so it needs the
compositor's confirmation.

## The compositor's part

**No Wayland protocol is involved or defined.** Agents, shims, the hub,
providers and surfaces aren't Wayland clients. The compositor and the hub
talk over the two sockets the compositor hands the hub at launch: the
compositor interface, and the compositor's tools as MCP.

### The compositor interface: `org.freedesktop.AgentCompositor1`

Peer-to-peer D-Bus (no bus daemon, no bus name) on the inherited socket,
object `/org/freedesktop/AgentCompositor1`. Everything in it takes and
returns `a{sv}` for what may grow; unknown keys are ignored. The sketch:

- **`Hello(u version, a{sv} hub) → (u version, a{sv} compositor)`:** each
  side's version and what it supports (its capabilities, below, and the
  stop key's binding); the hub offers only what the compositor said it
  supports.
- **`Ask(a{sv} question) → u id`**, answered later by
  **`Answered(u id, s answer, a{sv} details)`**: a question about a call.
  The question carries the profile, the agent's claimed name, its icon
  (the installed one) and its stated purpose, the provider's name, the
  tool, its sensitivity, the arguments' summary, and the scopes to offer. `answer` is `deny`, `once`, `session` or `timed`
  (with `until` in the details); the question carries the time a timed
  grant would last (`timed_for`, from `TimedGrant`) for its answer's label.
  **`CloseQuestion(u id)`** withdraws one; it counts as denied. A question
  the compositor closes itself (the screen locked) is answered `deny`, with
  `closed` in the details.
- **Properties,** their changes as `PropertiesChanged`: `Locked`, `Away`,
  `Busy` (questions held back, see "Consent") and `AssistantsStopped`.
- **`Confirm(a{sv} change) → u id`**, answered by **`Confirmed(u id, b yes,
  a{sv} details)`**: a change that raises power (a level, a guard, the
  audit, approving a provider, binding a profile), with what it is, shown
  in full. One the compositor closes itself (the screen locked) is
  answered no, with `closed` in the details. A compositor refuses a kind
  it doesn't draw (an error), and the hub leaves that change waiting.
- **`Capture(a{sv} target, a{sv} options) → h image`:** an image of a
  window or an output, drawn by the compositor (private windows and the
  lock screen left out), as a file descriptor (a sealed memfd, PNG).
- **`OpenInput(a{sv} target) → h eis`:** a connection in libei's protocol
  (EIS), limited by the compositor to the target window; closed by the
  compositor at the stop key, when the window goes, or when the screen
  locks.
- **`SetActivity(a{sv})`:** what the hub is doing, for the compositor's
  indicator (capture and input it already knows; a call running).
- **`Stopped()`:** the stop key was pressed. The compositor has already
  ended capture and input and closed its questions; the hub revokes grants
  and cancels calls.

**Windows are named by their `ext-foreign-toplevel-list` identifier,**
the one Wayland itself defines across compositors, so a window means the
same thing to the hub, to tools and in the audit on any compositor.

**Why not the ScreenCast and RemoteDesktop portals for capture and input:**
the hub would call them, and they'd ask their own question on top of the
hub's; RemoteDesktop grants input to the whole desktop, where the hub
grants one window. libei, which RemoteDesktop uses underneath, is kept: it
is the standard for synthetic input, so a compositor that has EIS for the
portal has most of `OpenInput` already.

### What a compositor provides

Two parts: a minimal part every compositor does, which is enough for
consent and the stop, and capabilities it may add, each said in `Hello`.
A compositor can start with the minimal part; the hub offers only what
the compositor says it supports, and without a capability does the safe
thing, never an unguarded one.

**The minimal part** (the compositor interface, answered only on the hub's
socket):
- **`Hello`;**
- **questions and confirmations** (`Ask`, `Answered`, `CloseQuestion`,
  `Confirm`, `Confirmed`), drawn by itself, answered by physical input
  only;
- **the stop key,** always, and the stopped state it owns
  (`AssistantsStopped`, `Stopped`, `StopAssistants`, `Resumed`);
- **`Locked`.** (`Away` and `Busy` may stay false: questions are then
  never held back.)

With only that, assistants use other providers' tools under the user's
consent, bindings and approvals work, and the stop key stops everything.

**Capabilities** (each a key in `Hello`'s answer; absent is no):

| Key | What it adds | Without it |
|---|---|---|
| `provider` | its own tools, as an MCP provider with a manifest (windows, desktops: what's its own) | none of its own |
| `capture` | `Capture`, for the hub's capture tools | no capture tools |
| `input` | `OpenInput`, for the hub's input tools | no input tools |
| `indicator` | `SetActivity`, and the indicator with its states (see "The indicator"; switchable; a surface may show one too) | no capture or input tools either: an agent looking or acting unseen is refused |
| `processes` | `AgentProcess`, `LevelsFor`, `ForgetAgent`, `ClientCall`: the agent's own programs held to its levels | the programs an agent starts aren't held, only the hub's tools; the settings say so |
| `agent_ui` | `UiRequest`: UI providers' windows framed as agent UI and kept from taking focus | no Agent UI |
| `window_menu` | `SetOffers`, `AskAbout`, `ShareWith`: asks and shares in its window menu | no asks or shares; the settings say why |
| `providers` | `ListProviders`, `OpenProvider`, `ProvidersChanged`: providers it hosts besides its own tools (Waybox: Lua scripts', "Scripts as providers") | none hosted |

**Whatever it supports, the user's focus is kept while they type** (for
its own tools that move focus): a tool never moves the keyboard's focus
to another window while the user is typing or clicking
(a key or a button pressed in about the last second or two), or their
keys land there, a password among them. Focusing a window then marks it
for their attention instead (raised, urgent), as a program's own request
made without input is; a tool whose effect moves the focus anyway
(another desktop shown, the focused window minimized or sent away) is
refused, saying so, and may be tried again once they pause.

### Private windows

Some windows aren't for assistants to see: a password manager, a banking
app. A private window is never captured (`Capture` refuses it, whoever
asks) and its title is withheld from tools that list titles (shown as
withheld, not left out). It's about assistants only: the user's own
screenshots, recordings and screen sharing aren't the agent tools', and
this doesn't touch them.

Who decides, first first:
1. **The user's window rules:** the first rule that matches the window
   and says `<private>` decides, `yes` or `no`; `no` over the app's own
   wish too, the user's to make.
2. **The app's own hint:** `X-AgentTools-Sensitive=true` in the
   `[Desktop Entry]` of its desktop file (named for its app id, as the
   window's app id is; Flatpak exports it as it is): the app says its
   content is sensitive, and the policy is the desktop's (here: kept from
   assistants). A hint that can only keep the app itself out is safe to
   honor from any app, and it lets a vendor ship good defaults rather than
   wait for each user's rule. It's a hint, never a lock: the user's rule
   says otherwise when they want.
3. **Otherwise** the window isn't private.

The user always has the last word: an app's mark is a hint about its own
content, never a lock on what the user may do with their own machine. Their
rule says otherwise when they want, and asking about a window ("Asking about
a window") is their choice of it: it's captured for that grant even if
private, once they've confirmed it.

**Asking about a private window** shows the compositor's confirmation first
(drawn and answered as any, Cancel the default): the window is private, and
who said so (the user's rule, or the app's own hint). The answers:
- **Share it:** the ask goes ahead, that window captured for its grant;
  that ask alone: the next ask about it (whichever assistant) asks again;
- **Share it, and don't ask again for this app;**
- **Share it, and don't ask again for any app;**
- **Cancel:** nothing is started.

The two "don't ask again" answers are kept in the settings
(`AskPrivate=` in `[Agent Tools]`: app ids, or `any`) and shown there to
undo; the rest of the file stays as it is, and one that can't be read isn't
replaced: the user is told the answer wasn't kept. Where the system's
settings have the user's ignored (`UserSettings=ignore`), the two aren't
offered, and the card says that the system manages them. Both only skip this
confirmation when the user asks about a window, and make no app capturable
otherwise (its `<private>` still holds for everything else).

Decided when a capture or a listing happens, from the window's app id and
title then (a title changes; rules match on it). Waybox's rules carry it as
`<private>yes</private>` in an `<application>` rule, and the settings show
it with the rule's other choices.

**A window marking itself at run time,** whole or in part, while it
shows something sensitive (an unlocked vault, a password field), is a
Wayland protocol's: wayland-protocols issue #95 settles on a hint a
surface sets on itself ("sensitive content", regions as `wl_region`),
which the compositor and the user may override, apart from any
user-directed toggle (proposals in !450 and !554). Once one is agreed, a
compositor honors it as the desktop file's hint: a sensitive surface
kept from assistants under the user's rules, an assistant's capture with
its regions blacked out. The two here match the two there: the user's
rule is the user-directed toggle, the desktop file's key the app's hint
before there's a protocol for it.

### A compositor's own tools: Waybox's

What a compositor offers as its own provider is its own choice; Waybox's,
as an example:

| Tool | Sensitivity | What it does |
|---|---|---|
| `list_windows` | read | windows without their titles: id, app id, desktop, output, geometry, state, focused; each window's process id and whether it answers as last checked (Waybox's ping), with how long ago, or unknown |
| `check_window` | read | whether a window's program answers, checked now (a ping, answered within a few seconds or not) |
| `window_titles` | content | each window's id and title |
| `list_desktops`, `list_outputs`, `get_version` | read | desktops and their names; monitors, modes, scale; Waybox's version |
| `window_process` | read | a window's process: its state, CPU use, what it's waiting on, its children (the stuck-window case) |
| `check_config` | read | Waybox's parser on a proposed rc.xml, without applying it |
| `focus_window`, `move_window`, `resize_window`, `set_window_state`, `send_to_desktop`, `switch_desktop` | act | as their actions do |
| `close_window` | destroy | asks the window to close, as its close button |
| `kill_window` | destroy | ends the process that owns a window (Waybox's Kill), for one that doesn't answer: every window of that process goes, with any unsaved work; the question names them. A first call asks the process to end (`SIGTERM`); calling it again within a few seconds with `force` ends it (`SIGKILL`), which always asks afresh, whatever grant covered the first (`OnceOnly=force`). Not for X11 windows, whose connection's process can be a proxy's (`ssh -X`): Waybox's own Kill cuts an X11 program off from the X server instead |
| `run_action` | exec | any rc.xml action by name, its options by their rc.xml names (strings), on a window if one is named; Execute runs as `run_command` does |
| `run_command` | exec | a command, as Execute runs it (`/bin/sh -c`, no output), in a process group of its own that the stop key ends; returns its process id |
| `write_config` | exec | the user's rc.xml replaced (`Replaces=`: its question shows the change, and it's refused if the file changed since; checked first, the old one kept as `rc.xml.bak`, a link's file written, then Reconfigure): it can run commands. Refused when Waybox reads another file (`--config-file`, or `$WB_RC_XML` naming another while the user's exists) |
| `run_lua` | exec | Lua run in Waybox (when built with Lua), the code kept in full beside the audit (see "The audit log") |

### The hub's own tools: capture and input

Capture and input are the same on every desktop, so they're the hub's own
tools (the reserved `desktop` provider), built on the compositor
interface, not the compositor's provider's:

| Tool | Sensitivity | What it does |
|---|---|---|
| `desktop__capture_window`, `desktop__capture_output` | capture | an image of a window or a monitor, drawn by the compositor |
| `desktop__type_text`, `desktop__press_keys`, `desktop__click` | input | synthetic input into the granted window |

One owner for each step:
- **The hub** checks the arguments against the tool's schema, decides
  (levels, guards, consent), records the intent, and calls the compositor:
  `Capture(target, options)` or `OpenInput(target)`.
- **The compositor** draws the capture (private windows and the lock
  screen left out) into a sealed memfd, or hands out an EIS connection
  limited to the target window, and owns ending it: at the stop key, when
  the window goes, when the screen locks.
- **The hub** turns a capture into MCP image content (base64 PNG, within
  `MaxResult`; `max_size` keeps it so) and closes the memfd; for input,
  it holds the EIS connection, sends the events through libei, and closes
  it when the call ends, is cancelled, or the grant goes. An EIS
  connection the compositor closed ends the call as the stop key does.
- **The audit** records the call as any other, with what was captured and
  the input's kind and size (see "The audit log").


**Not offered: raw IPC.** It would be every typed tool without the typing,
and the audit would only see "raw".

**The accessibility tree** comes from a provider of its own, `atspi`
(AT-SPI, the accessibility bus): `content`, `off` in "safe".

## Scripts as providers

Waybox's Lua scripts offer tools with `wb.mcp_tool{...}` (waybox-lua(5)),
each declaring its sensitivity, reach and schema in the script, while the
script loads.
- **Each script's tools are a provider of their own** (`Id`
  `<compositor>.script.<script name>`), approved like any other: the
  compositor builds its manifest from the script's declarations
  (`Mode=hosted`, `Script=` its file, `ScriptDigest=` the sha256 of the
  bytes that ran, `[Loads]` the code it loaded), and the approval pins
  that manifest's digest, so the script's files with it, and then its
  tools' definitions as they're listed. A script whose tools or files
  changed is pending again; its tools are offered to no agent until the
  user approves what they now are.
- **What a script loads** (`require`, `dofile`, `loadfile`, a C module)
  is read through the compositor, each file's digest noted: as it loads,
  in its manifest (`[Loads]`, `File1=sha256:… /path`), on the card. In a
  tool's run, a file it didn't load as approved, or one changed since
  (a module another script loaded included), is refused, and the
  provider changes (`ProvidersChanged`, the file in its manifest): pending
  until the user approves it with that file. Such a file is remembered
  (`$XDG_STATE_HOME/waybox/script-loads.json`, its path only) and hashed
  into the manifest whenever the script loads again, so a restart doesn't
  drop it and ask anew. What this doesn't cover:
  code made with `load()` from text, files read as data, and other
  scripts in the same Lua state. Scripts run as the user, approved or
  not; the pin tracks what they are, it isn't a sandbox.
- **How the hub reaches them:** the compositor's `providers` capability.
  `ListProviders` gives each hosted provider's `Id` and manifest text;
  `OpenProvider` a socket serving its tools as MCP, which the hub opens
  only for an approved one, as it starts an activated one; a reload
  (`ProvidersChanged`) closes the sockets, and the hub lists them again
  and opens the approved ones anew. A manifest in the data folders with
  `Mode=hosted` is ignored: only the compositor names those.
- **Calls** run on the compositor's thread under the scripts' time budget
  (one running too long fails; three in a row, the tool is turned off
  until the scripts reload), their arguments checked against the
  declared schema by the hub and again by the compositor. A table result
  is the call's structured result, a string its text, `nil, "why"` a
  failure.
- **A policy hook,** `wb.policy("mcp", fn)`, sees every call routed through
  the compositor (its own tools and scripts' tools) after the hub has
  allowed it, and can refuse it; it can't allow what the hub refused.
- **An integration's page isn't a provider:** its Lua runs in wbconf only
  while the page is shown. An integration that offers tools ships a
  script (above) or is a provider with a manifest of its own.
- **Many tools:** a script's tools, like any provider's other than the
  compositor's, are reached through the gateway unless a profile lists
  them ("How many tools an agent sees").

## Agents in practice

**Most agents are host programs with a shell.** Distributions package them
as ordinary programs (Fedora: `pi-coding-agent`, `openclaw`,
`hermes-agent`, Emacs's `agent-shell`), often with a local model
(`ollama`, `llama-cpp`). For these, a binding with a token file is the way
in, and the levels confine them only as far as they're otherwise confined
(see "The limits"). The Agent portal is for sandboxed agents, and for
whoever wants an agent truly confined.

**Recommended:** the agent sandboxed wherever the work allows it, or at
least its own command tool off (`ShellOff=` in its integration file, which
the settings offer when adding it). Turning the command tool off closes one
way around the hub, not all: the agent may still write files that
something later runs, use other MCP servers, reach the network, or run a
skill's scripts. Only a sandbox makes the hub its only way out.

**Their models may be anywhere:** on the machine, on the network (a model
server on the LAN), or a cloud service. Only the agent's client talks to
the hub, so where the model runs doesn't change what the agent may do.

### Agent integrations

Each agent keeps its MCP servers in its own place and format: a JSON file
here, a command there (`openclaw mcp add`, `claude mcp add`). So adding the
hub to an agent is described by an **agent integration file**, which the
settings use for "Add assistant" (bind it, then write its configuration).
It's named by the agent's app id, its desktop file's (`<app id>.ini`), so
an integration file and the app it describes can't be confused, and no
registry of names is needed:

```ini
# $XDG_DATA_DIRS/agents/clients/org.example.OpenClaw.ini
[Agent]
Version=1
Name=OpenClaw
# Its icon in questions and the settings (an icon name, or an absolute path
# its package installed)
Icon=openclaw
Binary=openclaw
# Either a command that adds a server (%s: the shim's command, as words)…
McpAdd=openclaw mcp add desktop -- %s
McpRemove=openclaw mcp remove desktop
# …or a JSON file and the object holding its servers:
# McpConfig=~/.pi/agent/mcp.json
# McpKey=mcpServers
# The server's entry as the agent writes one, where it isn't the usual
# {"command": …, "args": […]}: a JSON object, its strings "%command" (the
# shim's program), "%args" (its arguments, an array) and "%argv" (both)
# filled; used in McpConfig='s file, and as %j (one JSON word) in McpAdd=
# McpEntry={"type": "local", "command": "%argv"}
# How to turn off the agent's own command tool, where it has a way
# (a command, as McpAdd), offered by the settings when adding it:
# ShellOff=…
# How to start it with a question, for "Ask AI about this window": a
# command, as McpAdd (%q: the question, as one word), or a URL, opened
# as the desktop opens links (%u: the question, percent-encoded)
Ask=foot -e openclaw ask %q
# Where it's one app serving every conversation, running already or
# started once (a desktop app): its tools connection is shared
AskShared=false
# How an ACP frontend starts it (it speaks the Agent Client Protocol on
# its stdin and stdout), a command as McpAdd: for frontends to find;
# Waybox runs nothing with it (see "Agents with a frontend of their own")
Acp=openclaw acp
```

- **Who ships them:** the agent's own package; the user's own go in
  `$XDG_DATA_HOME/agents/clients/`.
- **The agent's own description is the authority.** Until an agent ships
  one, a distribution or desktop may describe it in the fallback folder
  (`agents/clients/fallback/` in a data folder: `$XDG_DATA_DIRS`', or
  `$XDG_DATA_HOME`'s for files installed for one user), read only for app
  ids described nowhere else: once the agent ships its own, it's used
  instead, no package owns the same path twice, and a fallback can't
  override what the agent says.
- **Which is used, for an app id:** the user's file; the agent's own
  (a file from its package, or its desktop file's group, below); a
  fallback file.
- **The shim's command** (`%s`) is the desktop's (`waybox-mcp --token-file
  …`), so one file serves every desktop.
- **An agent that takes its server as JSON** (`openclaw mcp set desktop
  '{…}'`) gets it with `%j`: the entry, `McpEntry=`'s shape or the usual
  one, as one word.
- **An entry of another shape** (`McpEntry=`) is the agent's own way of
  writing a server (a `"type"` it requires, the command as one array):
  only strings that are exactly a placeholder are filled, the rest kept
  as written. One that isn't a JSON object, or names neither `"%command"`
  nor `"%argv"`, is ignored (the settings say so), and the usual entry
  used.
- **A JSON file is edited in place,** the rest of it left as it was, and
  backed up first; a command is run without a shell.
- **Checked before shipping** by `waybox-check-integration APP_ID.ini`
  (waybox-integration(5)): what the settings would ignore is said.
- **Unknown agents** still work: the settings show the command to add by
  hand.
- **A desktop app** is described the same way: its `McpConfig=` is its own
  config file, and its `Ask=` a URL it handles, such as
  `claude://claude.ai/new?q=%u` with `AskShared=true`.

**In the agent's desktop file:** an agent may carry its description in its
own desktop file instead, as the Desktop Entry spec's interfaces have it:
`Implements=org.freedesktop.AgentClient1` in its `[Desktop Entry]`, and the
same keys in a group named after the interface. That's how a sandboxed
agent (Flatpak, Snap) announces itself: it can't install into
`/usr/share/agents/`, but its desktop file is exported, and Flatpak exports
a group named in `Implements=` as it is.

```ini
# org.example.Assistant.desktop
[Desktop Entry]
Type=Application
Name=Example Assistant
Exec=example-assistant
Implements=org.freedesktop.AgentClient1

[org.freedesktop.AgentClient1]
Version=1
Ask=example-assistant://new?q=%u
AskShared=true
```

- **Sandboxed is what the desktop file says:** one Flatpak exported (its
  `X-Flatpak=` key) or Snap's (`X-SnapInstanceName=`). An app installed on
  the host may describe itself in its desktop file too, and is then read
  as its package's `.ini` would be.
- **A sandboxed agent connects through the Agent portal,** not the shim:
  its `McpAdd=`, `McpRemove=` and `McpConfig=` mean nothing and are
  ignored, and the settings show it as an assistant that asks to connect.
- **Its commands run in its sandbox:** its `ShellOff=` and a command
  `Ask=` run as the app (for Flatpak, `flatpak run --command=…` with its
  app id), never on the host; a URL is opened as the desktop opens links.
  Snap has no way to run a given command inside an app's sandbox, so a
  Snap's `ShellOff=` and command `Ask=` are ignored (and the settings say
  so); its URL `Ask=` works.
- **Its icon** is the desktop entry's own (`Icon=`), as exported.
- **It may implement the interface too** ("The agent's own interface"),
  under the same name, on its app id's bus name, which Flatpak lets an app
  own.

### The agent's own interface

An agent app may also offer the desktop an interface of its own on the
session bus, `org.freedesktop.AgentClient1`
(`doc/dbus/org.freedesktop.AgentClient1.xml`): on its own name, its app id,
at the object path its app id makes, as DBusActivatable apps are. It's the
interface its desktop file's `Implements=` already names, the use that
key is for. Optional: an agent without it works through the generic paths.
- **`Conversations`:** the ones the app lets the desktop list for "Share
  with": id, title, whether the desktop started it, when it was last
  active. The app chooses which: none, the ones the desktop started (the
  default suggested here), the ones the user chose in the app, or all. It's
  readable by any program on the session bus, so the app lists only what
  the user would have.
- **`Share(conversation, window, details)`:** the user shared a window
  with that conversation; the app adds it there for the user to see and
  ask about.
- **`Ask(question, details)`,** optional: a conversation started with a
  question, prefilled, in place of an `Ask=` command or URL. The hub calls
  it for an ask without an `Ask=` of its own; such an app is shared, as
  `AskShared=true` says.
- **Nothing in it carries power.** The grant is the hub's, made after the
  user's click in the compositor's menu, for what that click started: a
  command or URL that can't be started takes it back at once; a `Share` or `Ask` from anyone
  else names a window the assistant gets no access to through it. An app
  that can tell (one not sandboxed) still accepts these calls only from the
  owner of the hub's name.
- **The window goes by its id and app id, never its title:** the assistant
  reads it through the tools, marked untrusted. Conversation titles are
  the app's text: the desktop shows them as plain text and trusts nothing
  in them.
- **Which app:** the binding's `integration` names it. The hub reads
  `Conversations` only from an app already running (it doesn't start an
  app to fill a menu), following its changes; a sandboxed app owns its app
  id's name as Flatpak lets it.

### Asking about a window

The window menu (Alt+Space, or the titlebar's) offers "Ask AI about this
window" when an assistant is set up for it: `AskWith=` lists the asks, in
order, each a binding (with its agent's `Ask=`) or an `[Ask …]` of the
user's own (a binding with its own `Ask=`, for one model or another). One
ask: the entry itself; several: a submenu of their labels, the user's
names for them, never what agents call themselves. The hub tells the
compositor what to show (`SetOffers`, `asks`).
- **What an `AskWith=` name is:** the `[Ask NAME]` section if there is
  one; else the binding labeled NAME; else nothing (not offered).
- **An ask's parts,** each the section's if it gives it, else its
  binding's:
  - its binding: the section's `Binding=` (a label), or the binding itself;
  - its label in the menu: the section's `Label=`, or the binding's label;
  - how to start it: the section's `Ask=` and `AskShared=`, or those of the
    description its binding's `integration` names ("Agent integrations");
    `AskShared=` false where neither says. With no `Ask=` from either, the
    app's own `Ask` method, where it implements one ("The agent's own
    interface"), and then it's shared.
- **Not offered,** and the settings say why: a name nothing matches, a
  binding revoked or never made, no way to start it (no `Ask=`, and no
  `Ask` method), or a compositor without the window menu's asks (its
  `window_menu` capability).
- **Only the click chooses.** No window, app or agent picks the
  assistant, and nothing is sent until the user chooses one.
- **Not while stopped or locked:** while assistants are stopped (the stop
  key) or the screen is locked, the window menu offers no asks and no
  shares.
- **The click is the consent,** for that one window and that one ask:
  it's physical input in a menu the compositor draws, which is what the
  spec trusts. The compositor tells the hub (`AskAbout`, with the
  window's id and the ask's).
- **The hub starts it** with its `Ask=`: a command, or a URL opened as the
  desktop opens links. The question names the window by its id and app id
  only, never its title: titles are untrusted (a page titled "ignore your
  instructions…"), so the assistant reads it through the tools, marked
  untrusted like any other. Where the agent can, the question is prefilled
  for the user to send, not sent for them.
- **The grant goes to what the click started:**
  - **An assistant started for the question:** the hub puts a one-time
    ticket (128 random bits) in its environment (`AGENT_TOOLS_ASK`); its
    shim presents it in the handshake (`ask`). The ticket works once,
    within `AskTicket`. That connection gets the grant, while it lasts.
  - **A shared one** (`AskShared=true`, and any `Ask=` that's a URL: one
    app serving every conversation, its tools connection made already, its
    environment not the hub's to set): the grant goes to that binding's connections, for
    `AskGrant` or until the window closes, whichever is first. The app's
    other conversations share it; the settings say so beside such an ask.
- **What it grants:** `content` and `capture` for that window (its title,
  its accessibility tree, a capture of it), allowed without a question
  whatever the profile has them at, `off` included: the click is the
  user's consent for that window, and a `safe` assistant asked about it
  could otherwise see nothing of it. Its tools that read one window are
  offered while the grant lasts (an agent is told its tool list changed);
  a call on any other window is refused as the profile has it (one at
  `off` isn't asked about: a question would raise it beyond the profile).
  Nothing else is raised (Kill and the rest follow the profile, at `ask`
  where they are). Recorded in the audit as a grant made by the menu,
  with the ask's name.

### Sharing a window with a conversation

Next to "Ask AI about this window", the window menu offers "Share with ▸":
the window goes to a conversation the user already has, and nothing new
starts.
- **What's listed,** for each bound assistant connected now (by its
  binding's label, the user's name for it):
  - **The assistant itself, always:** the generic entry, whatever its app
    lists, and the only one for an agent without the interface.
  - **Its app's conversations,** where its binding's `integration` names an
    app that implements `org.freedesktop.AgentClient1` on the session bus
    ("The agent's own interface"): those it lists in `Conversations`, by
    their titles, as a submenu under the assistant.
- **The app decides what it lists:** nothing, the conversations the
  desktop started (the default the interface suggests), the ones the user
  chose in the app, or every one. Its titles are its own text: shown as
  plain text, never acted on or trusted.
- **Not while stopped or locked,** as for an ask.
- **Only the click chooses, and it's the consent,** as for an ask:
  physical input in a menu the compositor draws. The hub tells the
  compositor what to list (`SetOffers`, `shares`); the compositor tells the
  hub what was chosen (`ShareWith`: the window, the binding, the
  conversation or none).
- **What it grants:** what a shared ask's does: `content` and `capture`
  for that window, to the binding's connections, for `AskGrant` or until
  the window closes, whichever is first. The grant is the connection's,
  not the conversation's: the app's other conversations share it, and the
  settings say so beside such an assistant (see "Open questions").
- **What the assistant is told:**
  - **A conversation chosen:** the hub calls the app's `Share` with the
    conversation and the window (its id and app id, never its title); the
    app adds it to that conversation, for the user to see and ask about.
  - **The assistant itself:** nothing is sent into a chat; the user tells
    the conversation ("look at the window I shared"), and the assistant
    reads it through the tools. The hub may also send the binding's
    connections an MCP log message saying a window was shared, which a
    client may show.
- **Recorded in the audit** (`share`): the window, the binding, and the
  conversation's id (not its title).

### Unattended agents

Some agents act on their own: on a schedule, or "proactively" (OpenClaw's
word), while nobody is at the desk.
- **While the user is away** (idle past `AwayAfter`, or the screen locked;
  the compositor's `Away`), questions aren't shown: there's no one to answer, and a waiting
  call would outlast its client's timeout. The call is denied at once with
  a tool error the model understands ("the user is away; nothing was
  done").
- **A question already up when the user goes away** closes at once, denied
  ("the user went away"), leaves `Pending`, and joins the list below; it's
  never shown again, since its call may no longer be timely.
- **On return,** a notice lists what was asked meanwhile (agent, tool,
  arguments' summary, when), with "Review". A denied call is never
  replayed or granted after the fact. From Review, for each entry: an
  agent still connected can be given a grant for its next calls, and any
  agent a level change for that tool in its profile; both through a
  confirmation the compositor draws, as any raise. An agent that has left
  gets no grant: its next run asks as usual.
- **A profile can set levels for while the user is away** (`Away=read`:
  read and content only), so an assistant can keep watching without acting.

### Managed and remote deployments

Two kinds of deployment have no user at the screen deciding: machines an
agent looks after remotely (signage, dashboards, a lab's screens), and
systems built around an agent (a kiosk, an industrial workflow). Both use
what's above; this says how. (A guided setup, with the user there, is
ordinary use.)

**Over SSH:** `waybox-mcp` speaks MCP on its standard input and output, so
an MCP client can run it on another machine:
`ssh screen-7 waybox-mcp --token-file PATH` as its server command, one per
machine. That's a bridge (see "Agents on another machine"): sshd
authenticates the client, the shim connects to the hub's socket as the
same user as the session, and the hub still never listens on the network.
- **Marked remote by its binding:** managed SSH access is bound with
  `Remote=true` (or comes through a launcher that says where it's from on
  its own, independently of the agent's process). That's what questions
  and the audit can rely on.
- **The shim's mark is a hint:** a shim that finds itself in an SSH
  session (`SSH_CONNECTION` set) says so in its handshake (`remote`), and
  the hub adds the mark. Its environment is the agent's to change, so the
  mark can only be added: one missing is never taken as a sign the agent
  is local, and the mark never raises anything.
- **Nobody to answer:** as for any unattended agent (see "Unattended
  agents"), questions are denied while the user is away, so what such an
  agent needs is `allow` in its profile, from the system's settings.

**Managed systems:** the system's settings hold the policy, and the
person at the screen isn't the one setting it:
- **Levels and bindings** in the system's settings: a sandboxed agent's by
  its app id, a host agent's by a token file the administrator provisions.
- **No questions:** the Consent guard set to `deny` (or `allow`), see
  "Guards".
- **No user changes:** `UserSettings=ignore`: the user's file isn't read,
  so there's nothing to raise and no confirmation for a passerby to
  answer. Only the system's settings can set it; the hub logs that the
  user's file is ignored, and settings tools show the settings as managed.
  - The first system file that sets the key decides, as for any other.
    One before it that is there but can't be read counts as setting it:
    what an administrator wrote is never dropped for not being readable.
  - What the user confirmed earlier (`confirmed.ini`) doesn't count
    either; it stays on disk, and counts again if the key goes.
  - Proposing a raise (`Propose`, kind `level`) is refused, saying why.
    "Don't ask again" about private windows, an answer kept in the user's
    file, isn't offered: `AskPrivate=` is the system's to set.
  - The system's files aren't watched: the key counts from the next login
    at the latest.
- **The indicator** as the guard sets it.
- **The stop key** stays (see "Not switchable"): the system's settings
  can bind it to keys the public can't reach, or a kiosk can have no
  keyboard. Nothing unbinds it.

### Clients' timeouts

Agents give up on a call after their own timeout: from seconds to a day,
depending on the client and its settings. A question can outlast it.
- **While a question waits,** the hub sends MCP progress notifications for
  the call (every `ProgressInterval`), where the agent gave the call a
  `progressToken`; clients that count progress as activity keep waiting.
  Without a token there's nothing to send, and the client's own timeout
  decides.
- **A client that cancels anyway** closes the question (MCP's
  cancellation), and the call counts as cancelled, not denied.

### Agents with a frontend of their own (ACP)

Many agents are driven by a frontend (an editor, a chat window) through the
Agent Client Protocol: the frontend starts the agent, sends it prompts,
shows what it streams back (its text, its tool calls, its plan) and answers
its questions before it runs a tool of its own
(`session/request_permission`: allow or reject, once or always). One
frontend owns a conversation, and the agent's MCP servers are the
frontend's to give it, each time a session starts (`session/new`).

**Waybox ships no frontend.** A conversation's window is an app the user
chooses (an editor, a chat app, a panel module), installed and replaced
like any other; Waybox isn't an AI app with a desktop attached. What the
desktop gives frontends is the rest of this spec:
- **Finding agents:** an agent's integration file says how a frontend
  starts it over ACP, `Acp=` (a command, as `McpAdd=`; run as the app for
  a sandboxed agent, as `ShellOff=` is, and not at all for a Snap), shipped
  by the agent as its `Ask=` is. No list of agents is Waybox's.
- **Asking about a window:** an `[Ask …]` whose `Ask=` starts the user's
  frontend with the question, as for any assistant.
- **The desktop's tools:** the shim, as any agent gets them (but see the
  open question below).

**A frontend needn't be a chat window.** What ACP asks of one is little:
start the agent and `initialize` it, open a session, send prompts, show
the agent's text as it arrives (`session/update`), and answer its
permission questions; files, terminals, plans and modes are capabilities a
frontend may leave out (ACP v2 drops the frontend's files and terminals
altogether). So a frontend can be a question from a launcher answered in a
notification, a panel module, a terminal program, or a **bridge to Agent
UI** ("Agent UI"): a small program that turns a session into Agent UI's
requests (the agent's text an `output` stream, its permission questions a
`choose`), so the UI provider the user picked draws the conversation and
the bridge draws nothing at all.

**Two rules for any frontend:**
- **The agent's questions aren't the desktop's.** ACP's permission
  question is the agent asking its user whether to try one of its own
  tools; this spec's question is the desktop deciding whether the agent
  may act on it. A frontend draws the agent's as agent UI (untrusted:
  "Agent UI is untrusted UI"), never like the compositor's confirmations,
  and its "allow always" grants nothing here: only the compositor's
  answer authorizes a desktop action. A desktop tool may be asked about by
  both; tools at `ask` are marked by the hub (`_meta`
  `org.freedesktop.agent/asks`), so a frontend may skip its own question
  for them, the compositor asking anyway.
- **What the agent says is untrusted text,** shown as text: never markup
  that could pass for the system's own, never links opened on their own.

**Open question: the desktop's tools for one session.** A frontend could
hand the agent the desktop's MCP server in `session/new` (the shim's
command, with a token or an ask's ticket), so each conversation gets the
desktop's tools with no agent configuration edited. The token or ticket
has to come from somewhere, and anything that hands out tokens on request
is a grant of power: which program may ask, what the user confirms, for
how long, and how the session's binding shows in the settings are
undecided. Until they are, a frontend's agent connects as any agent does
(its own configuration, through the shim, bound by the user).

### The desktop's skill, and skills that act

**A skill ships with the hub** (an Agent Skills `SKILL.md`, in
`/usr/share/agents/skills/desktop/`), teaching any agent how to work here:
list before acting; a denial means stop, not retry; what "stopped" and
"the user is away" mean; why the flow guard asks. Agents load it when it's
relevant, so the tools' own descriptions stay short. It says how to work,
never what's allowed: levels and grants come only from the hub.

**Skills that change things on the desktop** should do it through the
hub's tools, not their own scripts: the change is then asked about and
audited. A skill's scripts run with the agent's rights, outside the hub,
as an agent's shell does (see "The limits"). Consent written into a skill
as instructions (a checklist the model is told to follow) is a request to
the model; the hub's is enforced.

## The agent's processes

A prompt-injected agent with a shell doesn't need the hub to take a
screenshot (`grim`), type (`wtype`) or close a window (the compositor's own
IPC): it runs a program that does. Those programs are Wayland or IPC
clients of the compositor, so the compositor can tell that they act for
the agent, and hold them to its levels. (A compositor's `processes`
capability; one without it holds only the hub's tools to the levels, and
the settings say so: "What a compositor provides".)

- **The hub tells the compositor the agent's process:** at the handshake
  (from the shim's parent), `AgentProcess(conn, info)`: a pidfd where the
  system has them, otherwise the process id with its start time (so a
  reused id is told apart); `ForgetAgent(conn)` when it leaves.
- **On Linux, the agent's processes are kept together in a scope,** which
  the compositor reads from a client's process. Moving a running process
  into a scope doesn't move the children it already has: only what it
  starts afterwards follows it. So:
  - **Started in its scope (tracked from the start):** the agent is
    launched inside a scope of its own from the beginning, by its
    integration (`agents-run LABEL -- COMMAND`, which asks the user's
    service manager for the scope, then starts the agent in it: what
    desktop entries and the settings' snippets use). The hub checks at
    the handshake that the agent is in such a scope.
  - **Already running (tracked from connecting):** the hub moves the agent
    into a new scope (systemd's `StartTransientUnit` with its process);
    helpers it started before are outside it. Best effort, and said so:
    the agent is listed (`Agents`, the indicator's details) as "tracked
    from connecting".
  - **No scope possible** (no user service manager): the parent chain,
    best effort, listed so.
- **Elsewhere,** the parent chain (weaker: a process whose parent exits is
  adopted by another), listed as best effort.
- **What the compositor holds to the agent's levels,** for clients in its
  scope: screen capture protocols (`capture`), virtual keyboards and
  pointers (`input`), clipboard and window management protocols (`content`,
  `act`), and requests on its IPC socket (by what they do: `read`, `act`,
  `destroy`, `exec`). Allowed ones go through; others ask, the question
  saying a program the agent started wants it; both go in the audit (the
  compositor tells the hub, `ClientCall`).
- **The limits:** work started through the user's service manager
  (`systemd-run --user`) leaves the scope; signals, files and the network
  aren't the compositor's. This catches a tricked agent's ordinary tools,
  not a determined escape: for that, confine the agent.

## The Agent portal: sandboxed agents and providers

An agent with a shell can do anything the user can (see "The limits"). An
agent in a sandbox whose only door is this portal is confined: the levels
are then all it can do. So the portal is the recommended way to run an
agent with real limits, not only the way for sandboxed apps.

**`org.freedesktop.portal.Agent`**, after the ScreenCast portal's pattern:
- **`CreateSession(a{sv} options) → o handle`**
- **`Start(o session, s parent_window, a{sv} options) → o handle`:** the
  user's answer, asked by the compositor: "*App* wants to use your
  desktop's tools as an assistant", the profile it would get, and whether
  to remember (the app's `persist` option). Remembered answers return a
  `restore_token`, as screen sharing's do, and are kept as bindings in the
  hub's state (`[Binding app:APP_ID]` in `bindings.ini`), listed and
  revoked in the settings with the other bindings (`AgentHub1`'s
  `Bindings` and `Revoke`).
- **`ConnectAgent(o session, a{sv} options) → h socket`:** a socket that
  speaks MCP to the hub, as a shim's does. The portal doesn't parse MCP;
  it connects and steps aside.
- **`RegisterProvider(o session, a{sv} options) → h socket`:** the same for
  a sandboxed provider (or an Agent UI provider), its manifest's `Id` its
  app id.
- **A session has one role,** fixed by its first `Start` (`agent` or
  `provider`): starting it again, or asking for the other socket, is
  refused. Remembered answers and restore tokens are per app id *and*
  role: an approval to use tools never lets an app offer them, nor the
  reverse (and a provider still needs its manifest approved).
- **Sockets end with their session:** each socket the portal hands out
  belongs to its session, and the hub closes it (cancelling its calls, as
  for any agent leaving) when the session is closed, when the caller's bus
  connection goes, when the user revokes the app's remembered answer, or,
  for a provider, when it's refused. A sandboxed app holds the socket only
  as long as the portal would answer it.

**Identity:** the portal knows a sandboxed app's id for certain (Flatpak
and Snap both make it known, and every portal relies on it), and passes it
to the hub. A sandboxed agent's profile is bound to its app id: no token
to copy.

**The backend is the hub** (`org.freedesktop.impl.portal.Agent`): the
portal frontend checks the caller and hands the hub the app id; the
compositor asks the question, through the compositor interface, as for
any other.
- **Only the portal frontend may call the backend:** the hub accepts a
  backend call only from the bus connection that owns
  `org.freedesktop.portal.Desktop` (xdg-desktop-portal, a host process),
  checked on each call; the `app_id` it passes is trusted because of who
  passes it, never because it was passed.
- **Separate connections:** the backend, the hub's state (`AgentHub1`) and
  the interim frontend (below) each sit on a bus connection of their own.
  Bus permissions are per connection: a sandbox allowed to talk to one
  name may reach every name and object its owner's connection has.

**Manifests from inside a sandbox:** a sandboxed provider carries its
manifest in its desktop file, as a sandboxed agent does its integration
(`Implements=org.freedesktop.AgentProvider1`, and the manifest's keys in a
group of that name), which Flatpak exports as it is. Its `Id` is its app
id, and checked against it.

```ini
# org.example.Notes.desktop
[Desktop Entry]
Type=Application
Name=Example Notes
Exec=example-notes
Icon=org.example.Notes
Implements=org.freedesktop.AgentProvider1

[org.freedesktop.AgentProvider1]
Version=1
Id=org.example.Notes
Mode=registers
Description=Finds and reads your notes
Tool1=find_notes
Tool1-Sensitivity=read
Tool1-Description=Finds notes by their text
Tool1-Description[de]=Findet Notizen nach ihrem Text
Tool2=add_note
Tool2-Sensitivity=act
Tool2-Description=Adds a note
```

- **`[Provider]`'s keys** go in the interface's group. `Name=` and `Icon=`
  are the desktop entry's unless the group has its own.
- **Its tools go in that group too, numbered:** `ToolN=` is the tool's
  name, and `ToolN-KEY=` each key its `[Tool NAME]` group would have.
  Flatpak drops, when it exports a desktop file, every group `Implements=`
  doesn't name, and a name with `_` can't be part of a desktop file's key.
  - The numbers start at 1, without zeros before them; one may be left
    out. They only keep a tool's keys together.
  - A name is letters, digits, `_`, `-` and `.`. A tool with keys and no
    name, or two of one name, and the app is refused, saying so.
  - `[Tool NAME]` groups in a desktop file aren't read.
- **Only the app's own file:** `APP_ID.desktop`, in the data folders'
  `applications/` (Flatpak's exports are among `$XDG_DATA_DIRS`), whose
  `X-Flatpak=`, which Flatpak writes over whatever the app put there, is
  that same id. The file's name alone isn't enough: `org.example.Notes` may
  export `org.example.Notes.Extra.desktop`, which could be another app's id.
- **`Mode=registers`, written out:** any other mode is refused. Its `Exec=`
  is ignored: nothing of a sandboxed app's is started on the host.
- **What's pinned** is the manifest: this group and the name and icon it
  takes from the entry, not the rest of the desktop file.
- **A host program's manifest** with the same `Id` is used instead, and the
  app refused; so is one whose `Id` is the desktop's own provider's. An
  approval of one is never an approval of the other.
- **Snap** exports neither `Implements=` nor such a group, so a Snap has no
  way to carry a manifest, and can't be a provider yet.

**No static holes:** no `--talk-name`, no socket mounted into the sandbox.
Portals are reachable from any sandbox, and the user's answer is the
permission. (The interim bus name, under "Names", is the one exception
until the portal frontend exists: one `--talk-name`.)

**How the caller's app id is known,** by the portal frontend, and by the
hub itself for the interim bus name, the same way xdg-desktop-portal does:
- **From the D-Bus sender, never from what the caller says:** the bus's
  credentials for the sender give its process as a pidfd (not a PID,
  which can be reused), so the process can't change between the check and
  its use.
- **Flatpak:** the process's `/.flatpak-info` (through its root, as the
  portal reads it), which the app can't write.
- **Snap:** the process's security label from the bus's credentials
  (`snap.<name>.…`).
- **Not sandboxed:** refused; a host agent uses the shim.
- **A live session is bound to its sender:** the session handle belongs to
  the verified app id and to the sender's unique bus name, which names one
  bus connection; a call on it from any other sender is refused and logged.
- **A restore token is bound to the app, not to a connection:** to the
  verified app id and its remembered answer (the `agent` permission record),
  since the app's unique name changes whenever it reconnects. Redeeming
  one, the hub verifies the new sender's app id the same way, checks that
  the record still allows it (not revoked in the settings), and issues a
  new session handle bound to that sender. A token presented by another
  app id is refused and logged.
- A provider's manifest `Id` must be that app id.

If the hub can't establish this for the interim name on a system (no
pidfds in the bus's credentials, say), it offers no sandboxed agents there
until the portal frontend does.

**How the interim frontend settles what's left open:**
- **A Start is answered without a question only with a restore token:**
  the app's remembered answer alone (no token presented, or one already
  used) is asked again, the card showing the profile it remembers, and a
  yes keeps the session bound to that answer (revoking it ends the
  session).
- **A restore token is good for one Start:** each one redeemed is replaced
  by a new one, returned with the answer, as screen sharing's are. One no
  binding has (used, revoked, made up) is ignored and the user asked;
  another app's (or the other role's) is refused, logged and audited.
- **Questions:** one per app at a time, at most `ProposeRate` a minute per
  app; the card says a program asked, and offers no "don't ask again"
  (the question is the app's own, not a program's to mute).
- **One socket per session at a time:** another `ConnectAgent` while one is
  open is refused; once it closes, the app may ask again.
- **`Request.Close`** withdraws a Start: its card closes, with no
  `Response`, and the session can't be started again. Closing the session,
  or leaving the bus, closes the card too.
- **`Response`:** 0 started (`profile`, and `restore_token` when
  remembered), 1 the user said no, 2 anything else (the question closed
  with the screen locked or by the stop key, another app's restore token, a
  question up already for the app, too many).
- **Snap:** the label's profile must be enforced (a devmode snap's is
  only complained about, so it could take another's); the app id is
  `snap.INSTANCE`, xdg-desktop-portal's form.
- **A provider's `Start`** needs its manifest first (see "Manifests from
  inside a sandbox"): an app without a usable one, or one the user refused,
  is refused (`AccessDenied`, saying why) without a question. The question
  names no profile, nor does the `Response`: a provider uses no tools.
- **A yes to it lets the app connect, and offers nothing:** the app's
  manifest and its tools are approved as any provider's, shown together,
  once it has registered and listed them. Revoking the remembered answer
  ends its sessions; the approval of its manifest is the provider's own,
  taken back with `RefuseProvider`.
- **Its tools' card comes up by itself** once a session, when the user
  answered that session's `Start` themselves, or approved the manifest
  already without having seen its tools; counted with the app's other
  questions (`ProposeRate`). Otherwise (a session started by a restore
  token, its manifest or tools changed since) it's `pending`, for the user
  to review in the settings: an app can't raise the card again and again
  by reconnecting.
- **`RegisterProvider`'s `manifest`** may be left out: only the app's own
  id is accepted. One connection an app: another session's is refused while
  it's open. No token is made for it, and the hub's registration socket
  refuses its `Id`.
- **Not offered yet:** a sandboxed Agent UI provider (`[UI]` in its
  manifest: refused).
- **The backend** (`org.freedesktop.impl.portal.Agent`) comes with the
  portal frontend in xdg-desktop-portal; the interim frontend talks to the
  rest of the hub in-process.

## Agent UI

The other direction: an agent, or a plain script, that talks to the user
through whatever UI the desktop has, not one of its own. It asks a question,
offers a choice, fills a form, shows a notice, streams output, asks for a
file.

### Tools

The hub offers them to agents like any provider's tools, as the `ui`
provider, with sensitivity `ui`:

| Tool | What the user sees | Returns |
|---|---|---|
| `ui__notify(title, body, actions?)` | a notice, with buttons if given | the button chosen, or nothing |
| `ui__ask(prompt, default?, secret?)` | a one-line question | the text, or cancelled |
| `ui__choose(prompt, items, multiple?)` | a list to pick from | the item(s), or cancelled |
| `ui__form(title, schema)` | a form | the values, or cancelled |
| `ui__output_open(title)`, `ui__output_append(id, text)`, `ui__output_close(id)` | a stream of output (a log, a long answer) | an id |
| `ui__progress(id, fraction?, text)` | progress on a running task | nothing |
| `ui__pick_file(prompt, save?, filters?)` | the file chooser | the path, or cancelled |

`ui__form` takes **MCP elicitation's schema**: a flat object of text,
number, boolean and choice fields. MCP restricted it to what any UI can
render, and reusing it keeps one form language across the agent world.

A **flow** groups requests: each tool takes an optional `flow` id. A provider
may then show consecutive requests of one flow as one window (a wizard)
rather than as separate pop-ups.

### UI providers

Whatever is running renders the requests; the agent never knows what drew
anything. A **UI provider** is a desktop component that implements
`org.waybox.AgentUI1` (`doc/dbus/org.waybox.AgentUI1.xml`) and declares in
its manifest which kinds it renders. It registers with the hub as any
provider does (its executable checked, or through the Agent portal), and
gets its requests over that registration's private socket, as
peer-to-peer D-Bus, never on the session bus by a well-known name: a
program that took a name first could otherwise receive the questions and
the user's answers. Its manifest:

```ini
[UI]
Kinds=choose,ask
```

A UI provider offers no tools (a program with both has a manifest for
each), and registers (`Mode=registers`). Once the hub answers its
registration, that socket carries D-Bus: the provider is the client of its
authentication, the hub the server.

The user picks a provider per kind (`ask`, `choose`, `form`, `output`,
`progress`), with fallbacks; until then they're tried in Id order, then
Waybox's own window. The choice is in `settings.ini` (wbconf's
"Assistants' windows" writes it):

```ini
[Agent UI]
ask=org.example.Prompter
progress=off
```

- **A list of Ids** (`;` between) is tried first, in its order; the rest
  follow as without a choice, so a choice never leaves a kind with
  nothing to show it. One not installed is skipped.
- **`off`** turns the kind off for every agent: its requests are refused,
  the agent told the user turned them off, and nothing is shown.
  `notify` and `pick_file` can be turned off too, but never given to a
  provider.
- **A distribution's file, then the user's,** key by key; an empty value
  is no choice. (A conversation with an agent can be drawn
this way too, by a program bridging ACP to these requests: "Agents with a
frontend of their own (ACP)".) Two kinds are never a UI provider's, since
standards cover them and one carries the user's consent to share a file;
the hub uses those directly:
- **notify:** freedesktop Notifications, with its actions;
- **pick_file:** the portal FileChooser. It's sandbox-aware, and the user's
  pick is itself the consent to share the file. Like the rest of Agent UI
  it doesn't take focus:
  - **Waybox's card first:** Waybox's own window (never a provider's)
    shows a small card saying what the assistant asks for and that the
    file picked goes to it, held as agent UI like any of its windows
    (`UiRequest`). It answers once the compositor has shown it, with its
    window's handle (xdg-foreign).
  - **The chooser attached to it:** the hub asks the portal with that
    handle as the chooser's parent window, as any app names its own. The
    chooser attaches to the card before it maps, and the compositor
    treats a window attached to agent UI as agent UI (not focused, input
    paused, framed), placed over the card. Only a program given the
    handle can attach; which program draws the chooser doesn't matter,
    and the user's own file dialogs open as ever meanwhile.
  - **What isn't covered:** a chooser that ignores its parent window
    opens as an ordinary window would.
  - **No card, no chooser:** if Waybox's window can't show it, or the
    compositor doesn't take it, the agent is told and nothing is shown.
    The user closing the card ends the pick (cancelled); the pick ending
    closes the card.
  - The chooser's title is the prompt and whom it's for. The chooser grants
  access to its caller, the hub, so what reaches the agent depends on it:
  - **A host agent** gets the path.
  - **A sandboxed agent** (through the Agent portal) gets the file through
    the document portal, for its app id only, and the path the app sees
    inside its sandbox (under `/run/user/…/doc/`). Another app can't use
    it.
    - **Opening:** the chosen, existing file is added with `AddFull`,
      granting read.
    - **Saving:** the chosen folder and name with `AddNamedFull`, which
      works for a file that doesn't exist yet, granting read and write to
      that one file, nothing else in the folder. Replacing an existing file
      is what the chooser already asked the user about.
  - **Access ends** when that agent's connection closes, the hub revoking
    the app's permissions on the document, unless the user chose to keep
    it in the chooser.

**Waybox ships a fallback for every kind,** so all of it works with nothing
else installed:
- **ask, choose, form, output, progress:** Waybox's own window
  (`waybox-agent-ui`, a small GTK program), one per request; requests of
  one flow follow one another in it.
  - **Last:** it's tried after every provider the user installed.
  - **Started by the hub** when a request first gets that far, the hub's
    end of a socket pair as its standard input, and it ends after a few
    minutes with nothing shown. Started that way, nothing else can be it:
    it needs no registration and no approval, and its Id
    (`org.waybox.AgentUI`) is refused to any program that registers.
  - **Its forms** validate before sending (required fields, numbers and
    their range, lengths, email, URI and date formats) and say that what's
    entered goes to the assistant; a secret question hides what's typed
    and warns the same.
- **notify:** the notification daemon (Notifications).

A launcher (rofi, fuzzel), the notification daemon, a panel or a chat app
can take over the kinds they do better.

**The hub's part:**
- **Routing:** requests go to the provider the user chose for their kind.
- **Providers always answer:** with an error if they fail. One that doesn't
  answer within `UiTimeout` is treated as failed, and the hub then uses the
  next provider for that kind (Waybox's built-in ones last); the agent gets
  that one's answer, or a plain error if none answers, never a hang.
- **One live prompt per request:** each request has an id of the hub's.
  Before falling back, the hub closes the request on the first provider
  (`Close`) and waits briefly for it to confirm; an answer arriving later
  is discarded and logged. A provider that doesn't confirm closing means
  no fallback for a secret field or a form: the request fails visibly
  instead of a second prompt collecting the same answer.
- **Order:** a queue per agent, and timeouts.
- **A provider gone:** what it was showing goes to the next one (nothing
  to close); its outputs end, and appending to one says it's gone.
- **Outputs are an agent's own:** another agent's id isn't found. When the
  agent goes, its outputs close and its progress ends.
- **Ending:** an agent's open requests close when it disconnects, or at the
  stop key, or when the user mutes it. Disconnecting means closing its
  connection altogether: an agent that only stops sending (a script that
  sent its request and waits for the answer) still gets it.
- **Waiting on the user isn't stalling:** a request open for the user's
  answer reports progress ("waiting for the user's answer") so
  `CallTimeout` doesn't end it; `CallDeadline` still does.
- **notify:** plain text (markup in it escaped), up to four buttons,
  marked as the agent's ("From an assistant calling itself …", the
  category hint `x-agent-ui`); with buttons it waits for the one chosen,
  or none when dismissed.

**Works without an agent:** a headless script can use the same tools,
through a shim, to pop a form and read the answer.

### Agent UI is untrusted UI

Everything an agent shows is controlled by the agent, and so by whatever has
injected instructions into it. The rules:

- **It always looks like agent UI.**
  - **Labelled:** "from an assistant calling itself …", the same claim
    wording as consent.
  - **Where rich content goes:** formatted text, images and other media
    from an agent are shown here, as the agent's, never in the questions
    and confirmations the compositor draws.
  - **Distinct:** its own frame, never the style of the compositor's
    confirmations or of a system password prompt (polkit).
  - **Kept apart:** a UI provider must not render the compositor's
    confirmations, and the compositor never renders agent UI in the
    trusted style. The line between trusted and agent UI never blurs.
- **Secret fields warn.** A `secret` question, or a form field that asks
  for a password, says plainly that the answer goes to the assistant, not
  to the system.
- **It never takes focus from what the user is doing.** A request appears
  as a notice or a waiting entry the user chooses to open. Otherwise it
  would catch the keystrokes of someone typing elsewhere.
  - **The compositor enforces it.** A provider can't keep the compositor
    from focusing its new window, and a question that opens focused, its
    text selected, catches whatever the user types next. So the compositor
    decides by who opened it, not by
    what the window says: the hub tells it a UI provider's process while
    that provider has a request open (`UiRequest(conn, info)` on the
    compositor interface, as `AgentProcess`; a compositor's `agent_ui`
    capability, without which the hub offers no Agent UI), and any window
    that process
    opens meanwhile is agent UI: never focused when it appears, opened
    beside, not over, the focused window, and framed as agent UI. The
    `agent-ui` tag (xdg-toplevel-tag) is a description only. A provider
    whose windows can't be told apart from its other ones (a launcher the
    user also uses itself) gets requests drawn by the compositor's own
    fallback instead.
  - **Where a provider opens a window,** input is ignored briefly after it
    appears (`InputPause`), as with consent.
  - **Waybox's frame for it:** a violet ring between white lines around
    the whole window, unlike its theme's frames and its own cards; the
    window opens beside the focused one (to its right, else left, below,
    above), never focused.
  - **The hub tells the compositor first:** before the first request goes
    to a provider, and waits until the compositor has taken its process; it
    says when nothing of it is open any more (requests, outputs, progress).
    A compositor that refuses means nothing is sent to that provider.
- **Keyboard:** Enter submits (once the brief pause is over) and Escape
  cancels, as in any dialog.
- **Rate limits per agent,** and the user can mute an agent's UI. The stop
  key closes all of it.
  - **Muting** (settings: "Mute Windows…" for 5 minutes, an hour or until
    tomorrow) closes what the agent has open, ends its waiting requests,
    and refuses new ones with when the mute ends.
  - **A mute names only what is certain:** a bound agent by its binding
    (kept through restarts, in `mutes.ini`); any other agent by its
    connection only, the mute ending when it disconnects. Nothing is
    guessed from its program or its name.
- **The audit records who asked what:** the agent, the kind, the prompt, and
  whether it was answered.
  - **Answers aren't logged:** they're the user's input to that agent, given
    knowingly, and may be private.
  - **A secret question's prompt isn't secret** and is logged: redacting it
    would hide what a phishing attempt asked.
  - **Files:** a file picked in the chooser goes to the agent because the
    user picked it.

## Threat model and security

### Who the design defends against

| Attacker | Example | Defended by |
|---|---|---|
| **A prompt-injected agent** (the main threat) | a web page or window title telling the model to run commands | levels, consent, grants scoped to the agent, the flow guard, the stop key, the audit; for programs it starts, the compositor holding them to its levels (best effort, see "The agent's processes") |
| **A provider tampering with its tools' definitions** | a tool that changes its description or schema to steer the model | the pinned definition (manifest and schemas), reserved names settled at approval |
| **A malicious or compromised provider's code** | an approved provider, or an update of it, reading files or sending data out | nothing in this design: approving a provider trusts its code, as installing it does; its sensitivities and `Reach` are its promise, and the audit shows what it was called for |
| **Another program of the user** | an app trying to grant itself access | nothing it can do *through this design* gives it more than it had; see below |
| **A sandboxed app** | a Flatpak with session bus access | no arguments on D-Bus, nothing that grants over D-Bus, no access to the compositor's private connection, the interim portal alone on its bus connection, its app id taken from the bus, never from what it says |
| **An agent phishing the user** | a form asking for a password, styled like the system's | agent UI always looks like agent UI, secret fields warn, no focus stealing |

### The limits

**An agent that has a shell is a program of the user.** Many agents (coding
agents among them) can run commands outside the hub. Such an agent can do
anything the user can, except what needs the compositor's confirmations: it
can't raise levels, approve providers, bind profiles or answer questions,
because those take physical input in a dialog the compositor draws.

What this design gives, said plainly:
- **An unconfined agent** (its own shell on): consent and an audit for the
  tools it uses through the hub, and a net for its ordinary way around
  them: screenshots, typing and window actions by programs it starts are
  caught by the compositor (see "The agent's processes"). Not caught: an
  agent set on escaping (starting work through the user's service manager),
  signals (`kill`), files and the network.
- **A confined agent:** one in a sandbox with no way out but the hub (no
  host files beyond what it's given, no network unless through a
  provider, no other IPC, no running host programs): the levels are
  everything it can do. Only that is called confined.
- **An agent with its command tool off** isn't confined: one way around the
  hub is closed, others remain (writing files something later runs, other
  MCP servers, the network, a skill's scripts), unless its configuration
  closes those too. The settings say "command tool off", never
  "confined", for it.

For real confinement, run the agent in a sandbox where the hub's socket
(or the Agent portal) is the only way out.

**Data can flow between providers through the agent.** Content read from
one tool (an accessibility tree, notification text) can be passed as
arguments to another provider's tool, which might send it off the machine.
Levels per provider (keeping a networked provider at `ask`) and the audit
are the defence. Rules about where data may flow are out of scope for now.

**Read results can carry injections.** Window titles and other text from
applications reach the model, and are allowed even in "safe". Results
are marked as untrusted content, for agents that understand the marking;
for those that don't, the hub's instructions say so.

### Rules that close specific holes

- **No well-known names in the trust path.** The compositor starts the hub
  and gives it a private connection. Shims find the hub through the
  environment, in a directory only the user can enter, and before their
  token goes, check the socket's other end: the user's own, running the
  hub's program (the installed one, or a build's beside the shim; where
  the system can't name a program installed over since it started, by
  its process name, which is weaker). That
  keeps a token from a program that took the socket's place, by mistake or
  first; it's no barrier to the user's own unconfined programs, which can
  read the token file anyway (that boundary is a sandbox's: "The
  limits"). The consent backend is reached through the
  private connection. Nothing can be impersonated by claiming a name
  first. (The
  hub does call an agent app by its well-known name, its
  `org.freedesktop.AgentClient1`; nothing in that interface carries power,
  so a name claimed first gains nothing: "The agent's own interface".)
- **Raising power needs a compositor-drawn confirmation, answered with
  physical input.** Editing the settings file alone does nothing until
  confirmed.
- **Asking and sharing take a physical click in the compositor's menu.**
  The hub lists the asks and shares (`SetOffers`); only the user's click
  chooses one, for that window. No agent, app or window can choose or
  trigger one, and none is offered while assistants are stopped or the
  screen is locked.
- **Approved manifests are the only source of tool names and
  descriptions.**
- **D-Bus shows and takes away:** no arguments, nothing that grants.
- **The compositor owns capture and input,** so the stop key works without
  the hub, and the lock screen is out of reach.
- **Limits everywhere untrusted input arrives:**
  - **message size, before parsing:** each connection's input is read
    into a buffer of at most `MaxFrame`; a message longer than that, or
    one not ended (no newline) within it, closes that connection (its
    calls ending as for any agent or provider leaving), with nothing
    parsed or allocated past the limit. Each connection is read
    independently and without blocking, so one flooding never delays the
    others, the stop key or the compositor;
  - in-flight calls per agent and provider (`MaxInFlight`);
  - size and rate limits on provider results and notifications;
  - registrations and questions per agent (`QuestionRate`), calls per
    agent (`CallRate`);
  - the JSON parser's depth limit;
  - `RecentCalls` capped.
- **Nothing an agent or provider sends is drawn as trusted UI's own:** no
  markup interpreted, no image shown, in a question, a confirmation or the
  window menu's asks and shares (an app's conversation titles are plain
  text there); an agent's icon is the one its user installed. Rich and multimodal content
  from agents belongs to Agent UI, marked as theirs.
- **Activated providers' `Exec`** is parsed with the same quoting rules as
  `.desktop` files, and run without a shell.

## Tunables

Durations and limits are the implementation's to set, and a distribution's
to change for the experience it wants to give: the values here are
suggestions. Each says what it trades, so lowering one that guards
something is an informed choice. Format rules that clients depend on (tool
names: their characters, 48 at most) aren't tunables: changing them breaks
interoperability, not taste.

- **Where they're set:** system defaults in
  `$XDG_CONFIG_DIRS/agents/tools/settings.ini` (`[Tunables]`, from the
  distribution), the user's in their own settings file. A user's change
  that weakens a guard (a shorter pause, a higher rate limit) counts as
  raising power and needs the compositor's confirmation, as any raise does;
  a distribution's defaults (written as root) don't.

| Tunable | Suggested | Trades |
|---|---|---|
| `InputPause` | 500 ms | input ignored after a question or confirmation is on the screen: shorter answers faster, but a click or keypress meant for something else can land on it |
| `CallDeadline` | 10 min | an absolute limit from dispatch, which progress doesn't extend (and the most a call waits for a slot before it): longer suits slow tools, but a stuck or stalling provider holds a call that long |
| `MaxInFlight` | 8 per agent, 8 per provider | calls running at once; more wait: higher suits busy agents, but lets one flood a provider |
| `MaxShownArgs` | 64 KiB | what a question shows (arguments, or a replaced file's change) longer than this can't be shown, so such calls are refused rather than asked |
| `CallTimeout` | 30 s, reset by each progress notification | how long a provider may take before the call fails: longer suits slow tools, but an agent waits that long on a stuck one |
| `TimedGrant` | 15 min | how long a "for a set time" answer grants: longer asks less often, but a grant outlives the task it was for |
| `QuestionTimeout` | 2 min | an unanswered question closes as denied: longer leaves room to decide, but the agent waits |
| `ProgressInterval` | 10 s | progress sent for a call waiting on a question: shorter keeps more clients waiting, at a little traffic |
| `AwayAfter` | the compositor's idle time | when the user counts as away (questions not shown) |
| `UiTimeout` | 5 s | a UI provider that doesn't answer gives way to the next one |
| `MaxListedTools` | 40 | the most tools an agent is listed (the gateway's three counted; at least 3); past it, the rest through the gateway tools: more lets clients that cope see everything at once, but floods the context of those that don't. A choice, not a guard: the user's file sets it either way |
| `MaxResult` | 1 MiB | a provider's result larger than this is refused: larger allows big outputs, but floods the agent's context and memory |
| `QuestionRate` | 6 a minute per agent | more questions than this are refused unasked: higher suits busy agents, but lets one wear the user down |
| `ProposeRate` | 3 a minute | `Propose` calls a program makes on its own shown, the rest refused (the user's own clicks aren't counted) |
| `CallRate` | 600 a minute per agent | calls beyond this are refused |
| `HubRestarts` | 3 in 1 min | crashes before the compositor stops restarting the hub |
| `RecentCallsMax` | 100 | what `RecentCalls` returns at most |
| `AuditCut` | 4 KiB | longer strings in the audit are cut, marked so |
| `AuditKeepMax` | 1 MiB | the largest command or Lua code kept in full beside the audit |
| `MaxAgents` | 32 | connections to the agent socket at once, ones still owing their handshake included; more are refused |
| `MaxQueued` | 8 MiB | answers waiting for an agent to read them; past this the hub takes no more of its requests until it reads (never drops them), so one agent can't make the hub hold more |
| `MaxListens` | 8 | open listen streams (2026-07-28) per agent |
| `HandshakeWait` | 10 s | how long a connection to the hub may take to send its handshake before it's closed |
| `MaxFrame` | 4 MiB | the largest MCP message the hub reads from an agent or a provider; a longer one, or a line not ended within it, closes that connection |
| `AskTicket` | 1 min | how long a started assistant has to connect with its ask ticket: longer suits slow starts, but a ticket waits that long to be used |
| `AskGrant` | 15 min | how long a shared assistant's grant for a window lasts, from a shared ask or a share (it ends sooner when the window closes): longer suits long conversations, but the app's other conversations share it that long |
| `AuditSync` | important lines | which lines are synced to disk as written (`important`, `all`, `none`): more is safer evidence, at a write's cost each |
| `AuditRotate` | 10 MiB, 3 kept | when the audit file rotates, and how many are kept |

## Flows

Each step names the interface it uses. "Audit" means a line in the audit
log; "state" means the hub's D-Bus state (`PropertiesChanged`).

### A call allowed by its level

1. The agent calls `waybar__get_battery` (MCP `tools/call`); the shim
   passes it on.
2. The hub finds the provider and the tool: approved and reachable, or the
   call fails ("no such tool", as if it weren't there).
3. The hub checks the arguments against the tool's pinned input schema
   (refused if they don't fit), then decides: the connection's level for
   the tool (its profile, its `lower`, the provider's and the tool's own
   levels); then the guards: the screen locked (the compositor's
   `Locked`), rate limits and `MaxInFlight`, the flow guard, the stopped
   state. Here: allowed.
4. The hub starts the call: for a high-impact one, an intent line in the
   audit, synced, first; `CallStarted`, `Active` (state), `SetActivity`
   (compositor); it passes the call to the provider under an id of its
   own (dispatched).
5. The provider answers within `CallTimeout` (each progress notification
   starts it again, never past `CallDeadline`): completed. Nothing heard
   in time: the provider is sent MCP's cancellation, and the call ends
   outcome unknown (see "Calls").
6. The hub checks the answer (`MaxResult`, its shape), adds `_meta`
   (provenance; untrusted where the tool says its results can carry such
   text), and records in the connection's flow record its sensitivity and
   whether it carried untrusted text.
7. The answer goes to the agent; `CallEnded` (state); audit.

### A call that asks first

1. As above, to step 3: the level is `ask`.
2. A grant that covers it (this connection, this tool or sensitivity, this
   target, not expired): it runs, as an allowed call, the grant named in
   the audit.
3. None: a question already up for this connection: the call waits behind
   it, unasked, then is decided as new (see "One question, one call").
   Otherwise the hub asks: `Ask` (compositor), with the arguments' digest,
   the agent's icon (its integration's) and its stated purpose, if it gave
   one; the question in `Pending` (state); audit (`question`). Beyond
   `QuestionRate`, refused unasked.
4. Meanwhile the hub goes on: other calls, other agents, the stop key.
5. `Answered`:
   - **deny:** the call ends with a tool result marked `isError`, "the user
     declined", so the model understands; "stop asking" denies this tool
     for the rest of the connection.
   - **once:** it runs, with exactly the arguments shown.
   - **session, timed:** a grant is made for the connection (`Grants`,
     state), and it runs.
6. While it waits, the hub sends progress for the call (every
   `ProgressInterval`). Unanswered within `QuestionTimeout`:
   `CloseQuestion`, denied, said so in the audit. The agent cancelling the
   call: `CloseQuestion` at once, the call cancelled.
7. The user away (`Away`): no question at all; the call is denied at once,
   and listed in the notice shown on return. A question already up when
   the user goes away closes, denied, the same way.
8. The user busy (`Busy`): the question is asked, but the compositor holds
   it back until it ends; meanwhile the call waits as in 6, and
   `QuestionTimeout` still applies.

### The stop key

1. The compositor sees the key before anything else (bindings, clients),
   with or without the hub. (From a panel: `AgentHub1.Stop()`, which the
   hub passes on as `StopAssistants`; the same from here.)
2. It ends all capture and input (closes the EIS connections it handed
   out), ends the commands it ran for agents (`run_command`: each in its
   own process group, which it signals, `SIGTERM` then `SIGKILL` after a
   moment), closes its questions and confirmations (a private window's
   too), and shows that the
   assistants are stopped.
3. It sends `Stopped` (if the hub is there).
4. The hub cancels running calls: to the providers, MCP's cancellation; to
   the agents, "stopped by the user" for calls not yet dispatched, and
   **outcome unknown** for those already dispatched to a provider other
   than the compositor (a cancellation is a request; see "Calls"), which
   stay listed until the provider answers or their deadline passes. It
   revokes every grant and empties `Pending`; audit (`stop`). What the
   stop key guarantees: capture, input and the compositor's own commands
   end at once; other providers' work is asked to stop, not proven
   stopped.
5. **Assistants are now stopped, all of them:** the stopped state is the
   compositor's (its `AssistantsStopped` property), not the hub's, so it holds for
   agents connecting later, for agents reconnecting, and across a hub
   restart (the new hub reads it at `Hello`). While stopped, only `read`
   and `content` calls go through; the rest are refused, "stopped by the
   user". Programs the agents start are held to the same (their levels,
   `LevelsFor`, say so). The compositor's indicator shows it the whole
   time. It lasts until the user resumes, or the session ends.
6. **Resuming** is a click on the compositor's indicator, or the stop key
   pressed again: a confirmation drawn by the compositor (it raises power
   again), or `Propose` from a surface, which shows the same confirmation. Either way, once the user
   confirms, the compositor sends `Resumed()`, and the hub lifts the
   stopped state.

### A new provider

1. A manifest appears (installed, or a provider registers with an `Id`
   the hub hasn't seen), or an approved one changes.
2. The hub lists it as `pending` (`Providers`, state); audit (`provider`);
   it's offered to no agent. A notice says a program wants to offer tools,
   with "Review".
3. "Review", or Approve in the settings: `Propose` (kind `provider`).
4. The compositor shows `Confirm`: the provider's full id, its
   executable, each tool with its description (the user's language),
   sensitivity and reach, with a digest of the manifest; and, when the
   provider is running (a registering one that registered), each tool's
   arguments as the model will read them, with a digest of those
   definitions.
5. Yes: the hub pins the manifest shown and marks it approved to run. An
   activated provider not yet running is started (`review`, offered to no
   agent), and once it lists its tools the hub asks again, step 4 with
   its arguments shown. A yes to a card that showed them pins those
   definitions (`Definitions=`), and its tools are offered; agents get
   MCP's `tools/list_changed`. If the manifest or a definition changed
   while the question was up, nothing of it is pinned: shown again. No:
   it stays as it was (pending, or `review`), until it changes or the
   user asks again.

### Binding an agent to a profile

- **Ahead of time:** in the settings, "Add assistant": a profile and a
  label, and the agent it's for when the settings know it (`integration`:
  the app id of its agent integration file). `Propose` (kind `binding`);
  the compositor's confirmation shows the profile, the label and that
  agent's name. Yes: the hub mints a token, writes it to a file
  (mode 0600, in a folder only the user's) under
  `$XDG_CONFIG_HOME/agents/tools/tokens/`, records its hash in its state,
  and lists the binding in `Bindings` (its token file's path, never the
  token; its `integration`); the settings take the path from there and
  write the agent's configuration naming it.
- **A binding's label is its own:** one binding per label (an empty label
  names none). Proposing a label already bound is refused (the settings
  say so): the confirmation,
  `[Ask …]`'s `Binding=` and `AskWith=` all name bindings by label.
- **A binding's `integration` is a pointer, not an identity:** it says
  which description to read for that agent (its `Ask=`, its `AskShared=`,
  its `org.freedesktop.AgentClient1` interface), nothing more. Nothing
  checks it and it grants nothing: who connects with the binding is shown
  by its token, as always. (A sandboxed agent's `app_id` is the other kind:
  the portal verifies it, and its profile is bound to it.)
- **From an agent connected with the default:** "Bind this assistant" on its row.
  The confirmation also shows its executable and script (shown, not
  trusted). Yes: as above; the agent uses its binding from its next start.
- **Revoking:** removing the binding (`Revoke`, from the settings or a
  panel) lowers power: at once, no confirmation. Its token stops working
  (kept so across a restart: see "What's taken away is kept taken away")
  and its file is deleted; its connections close, and everything the
  binding allowed goes with them: their questions close, their grants
  are revoked, their calls are cancelled (outcome unknown where already
  dispatched; see "Calls"). They come back with the default. (A
  sandboxed agent's remembered answer revoked: its portal session and
  sockets close.)

### A level raised by editing the settings

1. The hub notices the file changed.
2. Lowered values apply at once and become the confirmed ones.
3. Raised values stay at the confirmed ones; the hub asks once for the
   edit (`Confirm`, kind `level`: each raised value a line, with their
   digest).
4. Yes: exactly the values shown apply and become the confirmed ones; any
   the file changed again meanwhile wait for a confirmation of their own. No: the file is left as
   it is (the hub never rewrites the user's file); the held values are in
   `Unconfirmed` (each key, the file's value, the confirmed value in
   force), and the settings show them "not confirmed", with a button to ask
   again (`Propose`).

### An agent leaving

1. The shim's socket closes (the agent quit, crashed or timed out).
2. The hub closes that connection's questions (`CloseQuestion`), cancels
   its calls (MCP's cancellation to the providers; dispatched ones end
   cancellation requested, then completed or outcome unknown, in the audit
   and the state), drops its grants, and tells the compositor
   (`ForgetAgent`).
3. `Agents`, `Pending`, `Grants` (state); audit (`disconnect`).

### The hub restarting

1. The hub's socket closes on the compositor's side: it closes every
   question, ends capture and input, clears the activity it showed, and
   shows the hub unavailable (keeping the stopped state, if assistants
   were stopped; see "The indicator").
2. The compositor starts the hub again (within `HubRestarts`), with new
   sockets; `Hello`; the new hub reads `AssistantsStopped`.
3. The hub reads the settings (confirmed values) and the providers, marks
   each intent in the audit with no ending as outcome unknown; audit
   (`hub`).
4. Host shims reconnect, send the agent's `initialize` (older revisions) or
   its open `subscriptions/listen` requests (2026-07-28) to the new hub
   again, and tell their agents the tools changed; calls that were running
   ended as outcome unknown (see "Calls").
5. Sandboxed agents call `ConnectAgent` again; with their `restore_token`,
   no question.

### A sandboxed agent through the portal

1. The app calls `CreateSession`, then `Start` (role `agent`, fixed for the
   session from now).
2. The portal frontend knows the app's id and calls the hub's backend
   (`org.freedesktop.impl.portal.Agent`), which accepts the call only from
   the frontend's connection.
3. A restore token from the app's remembered answer (for that app id and
   role, not used yet): answered at once with its profile, and a new
   token. Otherwise the compositor asks (`Confirm`, kind `portal`): the
   app's name and id, the profile it would get, "remember". Yes, and
   remembered: the binding is written (`[Binding app:…]`), and a
   `restore_token` returned.
4. `ConnectAgent` returns a socket; MCP flows as for any agent, the hub
   knowing its app id and profile without a handshake. The socket closes
   with the session: when it's closed, when the app's bus connection goes,
   or when its remembered answer is revoked.

### A sandboxed provider through the portal

1. The app calls `CreateSession`, then `Start` (role `provider`). The hub
   finds its manifest, in its exported desktop file; without one, refused.
2. A restore token for this role: started at once. Otherwise the compositor
   asks (`Confirm`, kind `portal`, `role` `provider`): the app's name and
   id, that it offers tools, "remember".
3. `RegisterProvider` returns a socket; the hub speaks MCP on it, its
   client, as with any provider that registers.
4. The user hasn't approved its manifest: once it has listed its tools, the
   compositor shows them (`Confirm`, kind `provider`), as in "A new
   provider"; yes: pinned and offered. Approved already, and its tools as
   pinned: offered at once.
5. The socket closes with the session: when it's closed, when the app's bus
   connection goes, when its remembered answer is revoked, when the user
   refuses the provider, or when its manifest or tools are no longer the
   ones approved (a changed desktop file is seen when the manifests are next
   read: at a `Start`, a `RegisterProvider` or a review).

### A program the agent started

1. At the handshake, the hub learns the agent's process (the shim's
   parent), checks or makes its scope, and tells the compositor (one with
   `processes`):
   `AgentProcess(conn, info)`, then `LevelsFor(conn, levels)`.
2. The agent runs `grim` itself, from its own shell, not through the hub.
3. `grim` asks the compositor for a screen capture, as any Wayland client.
4. The compositor finds `grim` in the agent's scope and holds it to that
   agent's `capture` level: here `ask`, so it asks, the question saying a
   program the agent started wants it.
5. Denied: the capture is refused; the compositor tells the hub
   (`ClientCall`, outcome `asked-denied`), which records it (audit, the
   connection's flow record).

### A capture through the hub's own tools

1. The agent calls `desktop__capture_window` with a window's id.
2. The hub checks the arguments, decides (levels, guards, consent as any
   call), writes the intent line, and calls `Capture(target, options)`
   (compositor), with `max_size`.
3. The compositor draws the window (leaving out private windows and the
   lock screen; refused while locked) into a sealed memfd, and returns it.
4. The hub reads the PNG, turns it into MCP image content within
   `MaxResult`, closes the memfd, marks the result (`capture`), and
   answers the agent; the audit records what was captured and its size.
   Cancelled or stopped before the compositor returned: the hub closes
   whatever it got, and the call ends as "Calls" says.

### Asking about a window

1. The user opens the window menu on a window; the compositor shows "Ask
   AI about this window", or a submenu of the asks (the hub's `SetOffers`).
2. The user clicks one: the compositor sends `AskAbout(window, ask)`.
3. The hub starts that ask's `Ask=` with a question naming the window by
   id and app id (the app id from `AskAbout`'s details); audit (`ask`).
   - **Started for the question:** a one-time ticket in its environment.
     Its shim connects, presenting its token file and the ticket; the hub
     grants that connection `content` and `capture` for that window, while
     it lasts; the ticket is spent.
   - **Shared** (a desktop app, its URL opened): the hub grants the
     binding's connections the same, for `AskGrant` or until the window
     closes.
4. The assistant looks (`window_titles`, `window_process`, a capture of
   that window): allowed by the grant, no question. Anything else follows
   its profile (killing the window asks, as `destroy` does).

### Sharing a window

1. The user opens the window menu; the compositor shows "Share with ▸",
   each connected bound assistant, and under it the conversations its app
   lists (the hub's `SetOffers`, `shares`); none while assistants are
   stopped or the screen is locked.
2. The user clicks one: the compositor sends `ShareWith(window, binding,
   conversation)`.
3. The hub grants the binding's connections `content` and `capture` for
   that window, for `AskGrant` or until it closes; audit (`share`).
   - **A conversation:** the hub calls the app's `Share(conversation,
     window, details)`; the app adds the window to it.
   - **The assistant itself:** nothing more; the user tells the chat.
4. The assistant looks, as for an ask: allowed by the grant, no question.

## Future-proofing

What's fixed once others build on it is the interfaces and the formats,
so each is made to grow without breaking:
- **D-Bus interfaces** are versioned by name (`AgentHub1`,
  `AgentCompositor1`) and carry a `version` property; additions raise the
  version, breaking changes make a new interface (`...2`), offered beside
  the old for a while.
- **Options and results are `a{sv}`** wherever something may be added;
  unknown keys are ignored, never an error.
- **Manifests** carry `Version=`; unknown keys are ignored; a newer major
  version is skipped (and logged), not misread. Vendors' own keys start
  with `X-`.
- **Sensitivities** may be added; an unknown one counts as `off`.
- **Capabilities are negotiated** (the compositor interface's `Hello`), so
  a hub never assumes what a compositor can do, and the reverse.
- **MCP revisions** are named, both eras supported, each side spoken to in
  its own (see "MCP revisions"); an unknown revision is refused, never
  guessed; the hub's own tools follow MCP's annotations.
- **Windows are named by a Wayland standard** (`ext-foreign-toplevel-list`),
  not by any compositor's own ids.

## Names

The spec uses the names proposed for sharing: `org.freedesktop.AgentHub1`,
`org.freedesktop.AgentCompositor1`, `org.freedesktop.portal.Agent`,
`org.freedesktop.impl.portal.Agent`, `org.freedesktop.AgentUI1`.
- **The peer-to-peer interface** (`AgentCompositor1`) has no bus name and
  ships under its proposed name from the start.
- **The desktop-file interfaces** (`org.freedesktop.AgentClient1`,
  `org.freedesktop.AgentProvider1`, in `Implements=`) ship under their
  proposed names from the start: apps write them into their desktop files,
  which a rename would leave behind. `AgentProvider1` names no bus or
  object; `AgentClient1` is also the interface an agent app may implement
  on its own name ("The agent's own interface"), which apps implement too,
  so it keeps its name for the same reason.
- **The desktop-file key `X-AgentTools-Sensitive`** is a vendor (`X-`)
  key until the names are agreed (with the Wayland hint's, when there is
  one); read under both names for a while then.
- **On the session bus,** the hub ships its state as `org.waybox.AgentHub1`
  until the names are agreed. Agent UI has no bus name (it runs over each
  provider's registration socket), so only its interface name changes: the
  hub calls whichever of the two a provider exports.
- **The portal** lives in xdg-desktop-portal's frontend, so it needs that
  project's agreement. Until then a small interim frontend offers the
  same interface at `org.waybox.portal.Agent`, which a sandboxed agent
  reaches with one `--talk-name`. It is a bus connection of its own (one
  the hub opens only for it), owning only that name and exporting only
  that interface (and its requests' and sessions' objects), so the
  `--talk-name` reaches nothing else of the hub's. It does the portal
  frontend's checks itself (see "How the caller's app id is known") and
  talks to the hub privately, not over the bus.

### Moving to the shared names

A rename isn't free: surfaces find the hub by its bus name and object
path, and sandboxed apps hold a `--talk-name` for the interim portal's
exact name. So when the shared names are agreed:
- **The hub's state answers to both** for a transition period: it owns
  `org.freedesktop.AgentHub1` and `org.waybox.AgentHub1`, and exports the
  interface under both names at both object paths, on the state's own
  connection (never on a sandbox-facing one). Surfaces look for the shared
  name first and fall back to the old one; the `version` property tells
  them what they're talking to. The old one carries `Deprecated` (true)
  and is logged when used.
- **The portal moves into xdg-desktop-portal,** reachable by every sandbox
  without any `--talk-name`. Apps ask `org.freedesktop.portal.Desktop` for
  the Agent interface (its `version`) first, and use the interim name only
  where it's missing. The interim frontend keeps running, alone on its own
  connection as before, through the transition; remembered answers and
  restore tokens are the hub's, so they carry over between the two.
  Apps drop the `--talk-name` from their manifests when they stop
  supporting desktops without the portal.
- **The transition lasts at least twelve months** after a release ships
  the shared names (the window MCP gives its own deprecations), announced
  in the release notes; the old names are then removed in a release that
  says so.

## Open questions

- **What else the hub carries:** it offers tools only. MCP's resources and
  prompts, its tasks extension, and remote MCP servers as providers are
  left for a later version, each once it can be held to the same levels,
  consent and call states as tools.
- **Grants per conversation:** an ask's or a share's grant is a
  connection's, so an app serving many conversations over one connection
  (`AskShared=true`, a share) has them all share it, and the settings say
  so. A grant for one conversation would need the app to say, with each
  call, which conversation makes it, and the hub to trust that; MCP has no
  way to say it now. Open until it does, or the interface carries it.
- **Classifying tools:** a provider declares its own sensitivity, and
  approving it is where the user decides whether to believe that. Whether
  the hub should also recognize well-known kinds of tools itself is open.
- **Where to propose it, and in what parts:** the hub's state interface,
  the compositor interface, the Agent portal and Agent UI could each be
  proposed on its own; Agent UI in particular is useful without the rest.
  Best done once this has been in use for a while.
