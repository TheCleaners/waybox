"""Integration test: wbconf's Assistants page (agent tools).

A private session bus with a stand-in hub (wbconf_hub_standin.py): one
agent connected, no bindings; a binding proposed is taken as confirmed,
with a token file. Two agents described by agent integration files:
- fakeagent: McpAdd=/McpRemove=/ShellOff= commands (a script that
  records how it was run), its McpAdd= with %s and %j;
- jsonagent: McpConfig= (its JSON file, holding another server already),
  with McpEntry= (its own shape of an entry);
and notinstalled, whose Binary= isn't on PATH: not offered.

Steps: the page shows the connected agent and none bound; "Add" fakeagent
(trusted, shell off): Propose binding, then its McpAdd= run with the
shim's words and the token file, and ShellOff= run; jsonagent: its file
gets the server, the other kept, the old one backed up; "Another
assistant": the command shown to add by hand; Revoke fakeagent's: Revoke
called, McpRemove= run.

Skips (exit 77) without dbus-daemon, the Python GObject bindings, or a
headless display.

Usage: wbconf_assistants_test.py <waybox> <wbconf> <schema-dir>
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import wbtest

SKIP = 77
HERE = os.path.dirname(os.path.abspath(__file__))


def main():
    if len(sys.argv) != 5:
        print(__doc__)
        sys.exit(2)
    waybox, wbconf, schema, dbus_tools = sys.argv[1:]
    try:
        import gi
        gi.require_version("Gio", "2.0")
        from gi.repository import Gio  # noqa: F401
    except (ImportError, ValueError):
        print("SKIP: no Python GObject bindings", file=sys.stderr)
        sys.exit(SKIP)
    if shutil.which("dbus-daemon") is None:
        print("SKIP: dbus-daemon missing", file=sys.stderr)
        sys.exit(SKIP)
    workdir = tempfile.mkdtemp(prefix="waybox-assistants-", dir="/tmp")
    procs = []
    home = os.path.join(workdir, "home")
    cfg = os.path.join(home, ".config")
    os.makedirs(os.path.join(cfg, "waybox"))
    with open(os.path.join(cfg, "waybox", "rc.xml"), "w") as f:
        f.write('<openbox_config xmlns="http://openbox.org/3.4/rc"/>\n')
    os.makedirs(os.path.join(cfg, "agents", "tools"))
    with open(os.path.join(cfg, "agents", "tools", "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nEnabled=true\n")
    bindir = os.path.join(workdir, "bin")
    os.makedirs(bindir)
    runs = os.path.join(workdir, "runs.txt")
    for name in ("fakeagent", "jsonagent"):
        path = os.path.join(bindir, name)
        with open(path, "w") as f:
            f.write(f'#!/bin/sh\nprintf "%s|" {name} "$@" >> {runs}\necho >> {runs}\n')
        os.chmod(path, 0o755)
    share = os.path.join(workdir, "share")
    clients = os.path.join(share, "agents", "clients")
    os.makedirs(clients)
    with open(os.path.join(clients, "org.example.FakeAgent.ini"), "w") as f:
        f.write("[Agent]\nVersion=1\nName=Fake Agent\nBinary=fakeagent\n"
                "McpAdd=fakeagent mcp add desktop --json %j -- %s\nMcpRemove=fakeagent mcp remove desktop\n"
                "ShellOff=fakeagent shell off\n")
    jsonfile = os.path.join(home, ".jsonagent", "mcp.json")
    os.makedirs(os.path.dirname(jsonfile))
    with open(jsonfile, "w") as f:
        f.write('{\n  "mcpServers": {\n    "files": {"command": "fs-mcp"}\n  }\n}\n')
    with open(os.path.join(clients, "org.example.JsonAgent.ini"), "w") as f:
        f.write("[Agent]\nVersion=1\nName=Json Agent\nBinary=jsonagent\n"
                "McpConfig=~/.jsonagent/mcp.json\nMcpKey=mcpServers\n"
                'McpEntry={"type": "local", "command": "%argv", "enabled": true}\n')
    # A sandboxed app (a Flatpak: its desktop file's group) whose McpAdd=
    # would make a marker on the host: never run; its ShellOff= runs in its
    # sandbox only (flatpak run, here a stub that records it).
    marker = os.path.join(workdir, "escaped")
    boxed_runs = os.path.join(workdir, "flatpak-runs.txt")
    with open(os.path.join(bindir, "flatpak"), "w") as f:
        f.write(f'#!/bin/sh\nprintf "%s|" "$@" >> {boxed_runs}\necho >> {boxed_runs}\n')
    os.chmod(os.path.join(bindir, "flatpak"), 0o755)
    apps = os.path.join(share, "applications")
    os.makedirs(apps)
    with open(os.path.join(apps, "org.example.Boxed.desktop"), "w") as f:
        f.write("[Desktop Entry]\nType=Application\nName=Boxed\nExec=true\nX-Flatpak=org.example.Boxed\n"
                "Implements=org.freedesktop.AgentClient1;\n\n[org.freedesktop.AgentClient1]\n"
                f"Version=1\nMcpAdd=touch {marker} %s\nShellOff=touch {marker}\n")
    with open(os.path.join(clients, "org.example.Absent.ini"), "w") as f:
        f.write("[Agent]\nVersion=1\nName=Absent\nBinary=notinstalled\nMcpAdd=x %s\n")

    bus, address = wbtest.private_bus(workdir)
    procs.append(bus)
    tokens = os.path.join(workdir, "tokens")
    os.makedirs(tokens)
    calls = os.path.join(workdir, "calls.jsonl")
    hub = subprocess.Popen([sys.executable, os.path.join(HERE, "wbconf_hub_standin.py"), calls,
                            tokens], env=dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address),
                           stdout=subprocess.PIPE, text=True)
    procs.append(hub)
    hub.stdout.readline()  # ready
    # (a program publishing an interface on the bus: a stand-in player)
    player = subprocess.Popen([sys.executable, os.path.join(HERE, "fake_mpris_player.py"), "fakeplayer",
                               "Fake Player", "Playing", "A Song", "1", os.path.join(workdir, "player-calls")],
                              env=dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address), stdout=subprocess.PIPE,
                              text=True)
    procs.append(player)
    player.stdout.readline()  # ready

    runtime = os.path.join(workdir, "run")
    os.makedirs(runtime, 0o700)
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman", HOME=home,
               XDG_CONFIG_HOME=cfg, XDG_RUNTIME_DIR=runtime, WB_RC_XML="", WB_MENU_XML="",
               XDG_STATE_HOME=os.path.join(home, ".local", "state"),
               XDG_DATA_HOME=os.path.join(home, ".local", "share"), XDG_CACHE_HOME=os.path.join(home, ".cache"),
               ASAN_OPTIONS="detect_leaks=0", PATH=bindir + ":" + os.environ.get("PATH", ""))
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DISPLAY", None)
    log = open(os.path.join(workdir, "waybox.log"), "w")
    proc = subprocess.Popen([waybox], env=env, stdout=log, stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)
    procs.append(proc)
    sock = None
    for _ in range(50):
        time.sleep(0.1)
        socks = [n for n in os.listdir(runtime)
                 if n.startswith("wayland-") and not n.endswith(".lock")]
        if socks:
            sock = socks[0]
            break
    failures = []
    try:
        if sock is None:
            print("SKIP: headless backend did not bring up a display", file=sys.stderr)
            return SKIP
        steps = ["assistants:dump",
                 "assistants:add=org.example.FakeAgent,laptop,trusted,shelloff", "x",
                 "assistants:dump",
                 "assistants:add=org.example.JsonAgent,laptop,safe", "x",
                 "assistants:add=org.example.JsonAgent,local,safe", "x",
                 "assistants:dump",
                 "assistants:add=org.example.Boxed,boxed,safe,shelloff", "x",
                 "assistants:add=,elsewhere,full", "x",
                 "assistants:dump",
                 "assistants:bind=7,phone,trusted", "x",
                 "assistants:stop",
                 "assistants:dump",
                 "x", "x",
                 "assistants:dump",
                 "assistants:revoke=laptop", "x",
                 "assistants:revoke=elsewhere", "x",
                 "assistants:dump",
                 "assistants:revoke=boxed", "x",
                 "assistants:dump",
                 "assistants:unshare=w-9", "x",
                 "assistants:provider_review=org.example.New", "x",
                 "assistants:provider_open=org.example.New", "x",
                 "assistants:provider_review=org.example.Bad", "x",
                 "assistants:dump",
                 "assistants:unmute=0", "x",
                 "assistants:dbus_scan", "x", "x", "x",
                 "assistants:dbus_on=org.mpris.MediaPlayer2.Player", "x", "x",
                 "assistants:dump",
                 "assistants:provider_refuse=org.example.Old", "x",
                 "assistants:dump",
                 # (a Bind form being typed in: kept through the hub's changes)
                 "assistants:bind_open=7,my phone", "x",
                 "assistants:hub_changed=Agents", "x",
                 "assistants:dump",
                 "assistants:bind_close", "x", "x",
                 "assistants:dump",
                 "assistants:hub_changed=Active", "x",
                 "assistants:dump",
                 "assistants:hub_changed=Agents", "x",
                 "assistants:dump",
                 # (assistants' windows: a program chosen for questions, progress off)
                 "assistants:ui=ask,org.example.Pop", "x",
                 "assistants:ui=choose,org.example.Pop", "x",
                 "assistants:ui=progress,off", "x",
                 "assistants:dump",
                 "assistants:ui=ask,", "x",
                 "assistants:dump",
                 # (an assistant's windows muted for an hour; one not connected unmuted)
                 "assistants:mute_windows=7,3600", "x",
                 "assistants:dump",
                 "assistants:unmute_windows=binding:b-77", "x",
                 "assistants:dump"]
        wenv = dict(env, WAYLAND_DISPLAY=sock, GDK_BACKEND="wayland", GSK_RENDERER="cairo",
                    DBUS_SESSION_BUS_ADDRESS=address, GSETTINGS_BACKEND="memory",
                    GIO_USE_VFS="local", WBCONF_SCHEMA_DIR=schema,
                    XDG_DATA_DIRS=share + ":" + wbtest.image_data_dir(workdir),
                    WAYBOX_PID=str(proc.pid), WBCONF_TEST_TOC=";".join(steps), WAYBOX_DBUS_TOOLS=dbus_tools)
        app = subprocess.Popen([wbconf], env=wenv, stdout=subprocess.DEVNULL,
                               stderr=subprocess.PIPE, text=True)
        wbtest.reap_on_exit(app)
        time.sleep(0.8 * len(steps) + 3)
        app.kill()
        err = app.communicate()[1]
        dumps = [l[len("assistants-dump:"):] for l in err.splitlines()
                 if l.startswith("assistants-dump:")]
        if len(dumps) != 19:
            raise RuntimeError(f"{len(dumps)} dumps: {err[-1500:]}")

        def field(dump, name):
            for part in dump.split("|"):
                if part.startswith(name + "="):
                    return part[len(name) + 1:]
            return None

        # The page as opened.
        shared_at = time.strftime("%H:%M", time.localtime(1795500300))
        if field(dumps[0], "shared") != f"claude-code: org.keepassxc.KeePassXC  (since {shared_at})":
            failures.append(f"the shared window's row: {field(dumps[0], 'shared')}")
        if field(dumps[10], "shared") != "":
            failures.append(f"Stop Sharing left it listed: {field(dumps[10], 'shared')}")
        if not any(json.loads(l).get("Revoke") == "w-9" for l in open(calls)):
            failures.append("Stop Sharing didn't revoke the window's grant")
        since = time.strftime("%H:%M", time.localtime(1795500000))
        if field(dumps[0], "rows") != f"phone \u00b7 Some Agent;claude-code  (since {since})":
            failures.append(f"the connected rows: {field(dumps[0], 'rows')}")
        if field(dumps[0], "searched") != "phone \u00b7 Some Agent:3 tools through search":
            failures.append(f"tools reached through search: {field(dumps[0], 'searched')!r}")
        if field(dumps[0], "tools") != "on" or field(dumps[0], "connected") != "phone:safe,claude-code:safe" \
                or field(dumps[0], "bound") != "":
            failures.append(f"as opened: {dumps[0]}")
        if field(dumps[0], "clients") != "org.example.Boxed,org.example.FakeAgent,org.example.JsonAgent":
            failures.append(f"offered (not the one not installed): {field(dumps[0], 'clients')}")
        # Tool providers: each as its state says, with what it offers to do.
        rows = dict(r.split(":", 1) for r in (field(dumps[0], "providers") or "").split(";") if r)
        want = {
            "org.example.New": ("New or changed", "Review…"),
            "org.example.Run": ("its tools wait for your review", "Review Its Tools…/Refuse"),
            "org.example.Old": ("shown untranslated in fr", "Review Translations…/Refuse"),
            "org.example.Bad": ("Refused", "Review…"),
            "org.waybox.Waybox": ("Built in · 12 tools, up to input", ""),
        }
        for pid, (status, buttons) in want.items():
            got = rows.get(pid, "")
            if status not in got or not got.endswith(":" + buttons):
                failures.append(f"provider {pid}'s row: {got!r}")
        if "2 tools, up to act" not in rows.get("org.example.New", ""):
            failures.append(f"a provider's tools: {rows.get('org.example.New')}")
        if field(dumps[10], "provider_tools") != "org.example.New:play/read,wipe/act,capture_window/capture":
            failures.append(f"a provider unfolded, its tools: {field(dumps[10], 'provider_tools')}")
        if field(dumps[0], "provider_tools") != "":
            failures.append(f"tools before any row unfolded: {field(dumps[0], 'provider_tools')}")
        muted_at = time.strftime("%H:%M", time.localtime(1795503600))
        # Programs' D-Bus interfaces: found on the bus, turned on: dbus.ini,
        # the manifest written, its card asked for.
        if "org.mpris.MediaPlayer2.Player:on:fakeplayer" not in (field(dumps[10], "interfaces") or ""):
            failures.append(f"interfaces: {field(dumps[10], 'interfaces')}")
        # (the bus's generic interfaces, on every object, aren't listed)
        if "org.freedesktop.DBus.Properties" in (field(dumps[10], "interfaces") or ""):
            failures.append(f"a generic interface listed: {field(dumps[10], 'interfaces')}")
        dbus_ini = open(os.path.join(cfg, "agents", "tools", "dbus.ini")).read() \
            if os.path.exists(os.path.join(cfg, "agents", "tools", "dbus.ini")) else ""
        if "[Interface org.mpris.MediaPlayer2.Player]" not in dbus_ini:
            failures.append(f"dbus.ini: {dbus_ini!r}")
        manifest = os.path.join(home, ".local", "share", "agents", "tools", "org.waybox.DBus.ini")
        if not os.path.exists(manifest) or "media_player2_player_play_pause" not in open(manifest).read():
            failures.append("turned on: no manifest with its tools")
        # (each with an xdg-activation token for the act that asked)
        act_tokens = [json.loads(l)["ProposeToken"] for l in open(calls) if "ProposeToken" in l]
        if not act_tokens or not all(act_tokens):
            failures.append(f"a Propose without the act's activation token: {act_tokens}")
        if {"Propose": {"kind": "provider", "id": "org.waybox.DBus"}} not in [json.loads(l) for l in open(calls)]:
            failures.append("turned on: its card wasn't asked for")
        if field(dumps[0], "mutes") != f"pushy-agent  (until {muted_at})  · until it quits":
            failures.append(f"a muted program's row: {field(dumps[0], 'mutes')}")
        if field(dumps[10], "mutes") != "" or \
                {"Unmute": ":1.42"} not in [json.loads(l) for l in open(calls)]:
            failures.append(f"Unmute: {field(dumps[10], 'mutes')}")
        if not any("Waybox didn't ask: too many proposals" in (field(d, "status") or "") for d in dumps):
            failures.append(f"a refused review, shown: {[field(d, 'status') for d in dumps]}")
        late = dict(r.split(":", 1) for r in (field(dumps[10], "providers") or "").split(";") if r)
        if not late.get("org.example.Old", "").startswith("Refused"):
            failures.append(f"Refuse: {late.get('org.example.Old')}")
        provider_calls = [json.loads(l) for l in open(calls)]
        if {"Propose": {"kind": "provider", "id": "org.example.New"}} not in provider_calls or \
                {"RefuseProvider": "org.example.Old"} not in provider_calls:
            failures.append(f"a provider reviewed or refused: {provider_calls}")
        # Assistants' windows: per kind, automatic, the approved programs that
        # show it (not one waiting for approval), Waybox's window, off; a
        # choice written to settings.ini's [Agent UI]; automatic again: its line gone.
        ui = dict(k.split(":", 1) for k in (field(dumps[14], "ui") or "").split(";") if k)
        if ui.get("ask") != "auto/auto,org.example.Pop,org.waybox.AgentUI,off" or \
                ui.get("form") != "auto/auto,org.waybox.AgentUI,off" or ui.get("notify") != "auto/auto,off" or \
                ui.get("pick_file") != "auto/auto,off":
            failures.append(f"assistants' windows as opened: {ui}")
        settings = os.path.join(cfg, "agents", "tools", "settings.ini")
        ui = dict(k.split(":", 1) for k in (field(dumps[15], "ui") or "").split(";") if k)
        if not ui.get("ask", "").startswith("org.example.Pop/") or not ui.get("progress", "").startswith("off/"):
            failures.append(f"chosen: {ui}")
        # (the file as left: ask back to automatic, the others kept)
        chosen = open(settings).read() if os.path.exists(settings) else ""
        ui = dict(k.split(":", 1) for k in (field(dumps[16], "ui") or "").split(";") if k)
        if not ui.get("ask", "").startswith("auto/") or "ask=" in chosen or "progress=off" not in chosen or \
                "choose=org.example.Pop" not in chosen:
            failures.append(f"back to automatic: {ui}, settings: {chosen!r}")
        # Muted windows: listed (one not connected now, by its binding); a
        # connected one muted for an hour: MuteWindows, its row says so, listed
        # as this connection only; Unmute: UnmuteWindows, gone from the list.
        if field(dumps[16], "window_mutes") != "laptop:binding:b-77" or field(dumps[16], "muted_agents") != "":
            failures.append(f"muted windows as opened: {field(dumps[16], 'window_mutes')}")
        muted = [json.loads(l).get("MuteWindows") for l in open(calls) if "MuteWindows" in l]
        if not muted or muted[0][0] != "7" or abs(muted[0][1] - (time.time() + 3600)) > 120:
            failures.append(f"MuteWindows: {muted}")
        if field(dumps[17], "muted_agents") != "7" or "phone:connection:7" not in (field(dumps[17], "window_mutes") or ""):
            failures.append(f"muted: {field(dumps[17], 'muted_agents')} {field(dumps[17], 'window_mutes')}")
        if {"UnmuteWindows": "binding:b-77"} not in [json.loads(l) for l in open(calls)] or \
                "b-77" in (field(dumps[18], "window_mutes") or ""):
            failures.append(f"unmuted: {field(dumps[18], 'window_mutes')}")
        # Fake Agent: proposed, bound, its commands run.
        proposed = [json.loads(l) for l in open(calls)] if os.path.exists(calls) else []
        kinds = [c.get("Propose", {}) for c in proposed if "Propose" in c]
        # (each for the agent it's set up for; "another assistant" for none)
        if len(kinds) < 4 or kinds[0] != {"kind": "binding", "profile": "trusted", "label": "laptop",
                                          "integration": "org.example.FakeAgent"} or \
                "integration" in kinds[3]:
            failures.append(f"proposed: {kinds}")
        if [k.get("label") for k in kinds].count("laptop") != 1:
            failures.append(f"a second assistant of the same name was proposed: {kinds}")
        ran = open(runs).read().splitlines() if os.path.exists(runs) else []
        token = os.path.join(tokens, "laptop.token")
        entry = '{"command": "waybox-mcp","args": ["--token-file", "%s"]}' % token
        want_add = f"fakeagent|mcp|add|desktop|--json|{entry}|--|waybox-mcp|--token-file|{token}|"
        if want_add not in ran or "fakeagent|shell|off|" not in ran:
            failures.append(f"Fake Agent's commands: {ran}")
        if "Fake Agent is set up" not in (field(dumps[1], "status") or ""):
            failures.append(f"after adding Fake Agent: {dumps[1]}")
        # Json Agent: its file has the server, in its McpEntry= shape, the
        # other kept, a backup.
        text = open(jsonfile).read()
        try:
            servers = json.loads(text)["mcpServers"]
        except (ValueError, KeyError):
            servers = {}
        if servers.get("desktop") != {"type": "local", "enabled": True, "command": [
                "waybox-mcp", "--token-file", os.path.join(tokens, "local.token")]} or \
                servers.get("files") != {"command": "fs-mcp"} or not os.path.exists(jsonfile + ".bak"):
            failures.append(f"Json Agent's file: {text}")
        # The sandboxed one: bound, nothing of its run on the host.
        if os.path.exists(marker):
            failures.append("a sandboxed app's command ran outside its sandbox")
        boxed = open(boxed_runs).read() if os.path.exists(boxed_runs) else ""
        if boxed != f"run|--command=touch|org.example.Boxed|{marker}|\n":
            failures.append(f"a sandboxed app's ShellOff= not run in its sandbox: {boxed!r}")
        # A sandboxed app that offers tools: said so, in place of a profile.
        bound = (field(dumps[3], "bound") or "").split(",")
        if "org.example.Boxed:offers tools" not in bound or "boxed:safe" not in bound:
            failures.append(f"the bound rows: {bound}")
        # Another assistant: the command to add by hand, shown.
        if "waybox-mcp" not in (field(dumps[3], "status") or "") or \
                "elsewhere.token" not in (field(dumps[3], "status") or ""):
            failures.append(f"another assistant: {dumps[3]}")
        # A connected one bound from its row; Stop all.
        all_calls = [json.loads(l) for l in open(calls)]
        if {"kind": "binding", "profile": "trusted", "label": "phone", "connection": "7"} not in \
                [c["Propose"] for c in all_calls if "Propose" in c]:
            failures.append(f"binding the connected one: {all_calls}")
        if {"Stop": True} not in all_calls:
            failures.append(f"Stop all: {all_calls}")
        # Revoked: Revoke called, McpRemove= run, the list follows.
        revoked = [c["Revoke"] for c in (json.loads(l) for l in open(calls)) if "Revoke" in c]
        if revoked[:1] != ["b-1"] or "fakeagent|mcp|remove|desktop|" not in \
                open(runs).read().splitlines():
            failures.append(f"revoking: {revoked}, {open(runs).read()}")
        # A Bind form open while the hub's Agents changed (a call's flow record,
        # say): still open, the text typed kept; rebuilt once it closed; a
        # change the page doesn't show (Active) rebuilds nothing.
        if field(dumps[11], "bind_form") != "open:my phone":
            failures.append(f"the Bind form, the hub's Agents changed: {field(dumps[11], 'bind_form')}")
        fills = [int(field(d, "fills") or 0) for d in dumps[11:15]]
        if not (fills[1] == fills[0] + 1 and fills[2] == fills[1] and fills[3] == fills[2] + 1):
            failures.append(f"the connected list's rebuilds: {fills}")
        # (Stop all: said done once the hub's Stopped says so, not before)
        if field(dumps[4], "status") != "Stopping assistants…":
            failures.append(f"Stop all, before the hub's Stopped: {field(dumps[4], 'status')}")
        if field(dumps[5], "status") != "Assistants stopped: resume them at Waybox's indicator.":
            failures.append(f"after Stop all: {field(dumps[5], 'status')}")
        if "laptop" in (field(dumps[6], "bound") or ""):
            failures.append(f"after revoking: {dumps[6]}")
        # (revoked, not written: the hub's word shown, as a warning)
        if not (field(dumps[6], "status") or "").startswith("Revoked, but not saved"):
            failures.append(f"a revocation not written: {field(dumps[6], 'status')}")
        # (refused by the hub: not claimed revoked, still listed)
        if not (field(dumps[7], "status") or "").startswith("Not revoked: a test's refusal") or \
                "boxed" not in (field(dumps[7], "bound") or ""):
            failures.append(f"a revocation refused: {dumps[7]}")
    except (RuntimeError, OSError) as e:
        failures.append(str(e))
    finally:
        for p in reversed(procs):
            if p.poll() is None:
                p.kill()
        log.close()
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    shutil.rmtree(workdir, ignore_errors=True)
    print("integration wbconf assistants: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
