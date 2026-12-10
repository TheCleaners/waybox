#!/usr/bin/env python3
"""Integration test: Lua scripts' tools, the providers the compositor hosts
(doc/agent-tools.md, "Scripts as providers"; waybox-lua(5), wb.mcp_tool),
on a headless Waybox with a stand-in hub (agent_hosted_standin.py).

1. Hello says "providers"; ListProviders names init.lua's tools as
   org.waybox.Waybox.script.init: its manifest (Mode=hosted, the script's
   path, the sha256 of the file that ran, each tool's title, sensitivity,
   reach and untrusted); a script without tools isn't listed; one whose
   name can't name a provider is refused (logged);
2. OpenProvider: an unknown Id refused (UnknownObject); init's opened, its
   tools listed with their schemas;
3. calls: a table result (structuredContent and its text); a string; nil
   and why (an error result); an error raised; arguments that don't fit the
   schema refused (the compositor checks too); an act tool that runs an
   action;
4. the time budget: a call that runs too long stopped (an error result);
   after three in a row the tool is turned off;
5. wb.policy("mcp"): it refuses a script's call and one of the
   compositor's own tools (with or without a reason); others pass;
6. wb.mcp_tool from a callback (not while its script loads): refused;
7. the code it loads: what init.lua loaded as it loaded (require, nested,
   and dofile) in its manifest's [Loads], with their digests; in a tool's
   run, a module not loaded then (require), one another script loaded
   (from the cache), and a file changed since (dofile) refused, each
   making the provider change (ProvidersChanged, the file in its
   manifest); once listed, the same module loads;
8. a Reconfigure with the script changed: ProvidersChanged, the old socket
   closed, the new manifest (another digest, its new tool) listed, with
   the files its tools loaded in their runs (kept for the next start, in
   $XDG_STATE_HOME/waybox/script-loads.json): loading them again asks
   for nothing.

Usage: agent_script_tools_test.py <waybox>
"""
import hashlib
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

import wbtest

SKIP = 77
HERE = os.path.dirname(os.path.abspath(__file__))
ID = "org.waybox.Waybox.script.init"

INIT_LUA = r"""
package.path = "@LIB@/?.lua;" .. package.path
local helper = require("helper")
dofile("@LIB@/extra.lua")
wb.mcp_tool{ name = "lazy", description = "Requires a module in its run", sensitivity = "read",
  run = function() return require("lazy").word end }
wb.mcp_tool{ name = "redo", description = "Runs extra.lua again", sensitivity = "read",
  run = function() return dofile("@LIB@/extra.lua") end }
wb.mcp_tool{ name = "shared", description = "Requires what another script loaded", sensitivity = "read",
  run = function() return require("shared").word end }
wb.mcp_tool{
  name = "echo", title = "Echo some text", sensitivity = "read",
  description = "Echoes its text, with the current desktop",
  args = { type = "object", properties = { text = { type = "string" } },
           required = { "text" }, additionalProperties = false },
  run = function(a) return { echoed = a.text, desktop = wb.desktop().current } end,
}
wb.mcp_tool{ name = "text", description = "Plain text", sensitivity = "read", untrusted = false,
  run = function() return "hello" end }
wb.mcp_tool{ name = "fail", description = "Fails, saying why", sensitivity = "read",
  run = function() return nil, "no luck" end }
wb.mcp_tool{ name = "huge", description = "Answers too much", sensitivity = "read",
  run = function() return string.rep("x", 1100000) end }
wb.mcp_tool{ name = "boom", description = "Raises an error", sensitivity = "read",
  run = function() error("kaboom") end }
wb.mcp_tool{ name = "spin", description = "Runs forever", sensitivity = "read",
  run = function() while true do end end }
wb.mcp_tool{ name = "go-two", description = "Goes to desktop 2", sensitivity = "act",
  reach = "local", run = function() wb.go_to_desktop(2); return "done" end }
wb.policy("mcp", function(c)
  if c.tool == "echo" and c.arguments.text == "forbidden" then return "not that word" end
  if c.provider == "org.waybox.Waybox" and c.tool == "get_version" then return false end
end)
wb.timer(10, function()
  local ok, err = pcall(wb.mcp_tool, { name = "late", description = "x", sensitivity = "read",
    run = function() end })
  wb.log("late " .. tostring(ok) .. " " .. tostring(err))
end)
"""


def main():
    waybox = sys.argv[1]
    try:
        import gi
        gi.require_version("Gio", "2.0")
    except (ImportError, ValueError):
        print("SKIP: no Python GObject bindings", file=sys.stderr)
        return SKIP
    work = tempfile.mkdtemp(prefix="waybox-scripttools-", dir="/tmp")
    try:
        return run(waybox, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)


def run(waybox, work):
    out = os.path.join(work, "hub.out")
    cmds = os.path.join(work, "hub.cmds")
    open(out, "w").close()
    open(cmds, "w").close()
    runtime = os.path.join(work, "run")
    os.makedirs(runtime, 0o700)
    cfg = os.path.join(work, "config")
    os.makedirs(os.path.join(cfg, "agents", "tools"))
    os.makedirs(os.path.join(cfg, "waybox"))
    with open(os.path.join(cfg, "agents", "tools", "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nEnabled=true\n")
    with open(os.path.join(cfg, "waybox", "rc.xml"), "w") as f:
        f.write('<?xml version="1.0"?>\n<openbox_config xmlns="http://openbox.org/3.4/rc">'
                '<desktops><number>2</number></desktops><waybox><ipc enabled="yes"/>'
                '<scripts budget="20"><script>notools.lua</script><script>bad name.lua</script>'
                '</scripts></waybox></openbox_config>\n')
    lib = os.path.join(work, "lib")
    os.makedirs(lib)
    for name, text in (("helper", 'local d = require("deep")\nreturn { word = "helper" }\n'),
                       ("deep", "return {}\n"), ("extra", 'return "extra"\n'),
                       ("lazy", 'return { word = "lazy" }\n'), ("shared", 'return { word = "shared" }\n')):
        with open(os.path.join(lib, name + ".lua"), "w") as f:
            f.write(text)
    init = os.path.join(cfg, "waybox", "init.lua")
    with open(init, "w") as f:
        f.write(INIT_LUA.replace("@LIB@", lib))
    with open(os.path.join(cfg, "waybox", "notools.lua"), "w") as f:
        f.write('wb.log("notools loaded")\nrequire("shared")\n')
    with open(os.path.join(cfg, "waybox", "bad name.lua"), "w") as f:
        f.write('wb.mcp_tool{ name = "x", description = "x", sensitivity = "read", '
                'run = function() end }\n')
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
               XDG_RUNTIME_DIR=runtime, XDG_CONFIG_HOME=cfg,
               XDG_DATA_HOME=os.path.join(work, "data"),
               XDG_STATE_HOME=os.path.join(work, "state"),
               XDG_DATA_DIRS=os.path.join(work, "data-dirs"),
               WB_RC_XML="", WB_MENU_XML="", STANDIN_OUT=out, STANDIN_CMDS=cmds,
               WAYBOX_AGENT_HUB=f"{sys.executable} {os.path.join(HERE, 'agent_hosted_standin.py')}")
    for k in ("WAYLAND_DISPLAY", "DISPLAY", "WAYBOX_SOCK", "WAYBOX_PID"):
        env.pop(k, None)
    log_path = os.path.join(work, "waybox.log")
    log = open(log_path, "w")
    proc = subprocess.Popen([waybox, "--debug"], env=env, stdout=log, stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)
    failures = []

    def logtext():
        log.flush()
        return open(log_path).read()

    def answers():
        with open(out) as f:
            return [json.loads(l) for l in f if l.strip()]

    def wait_for(pred, timeout=10.0):
        end = time.time() + timeout
        while time.time() < end:
            got = pred(answers())
            if got:
                return got
            time.sleep(0.05)
        return pred(answers())

    seq = [0]

    def ask(**cmd):
        seq[0] += 1
        cmd["seq"] = seq[0]
        with open(cmds, "a") as f:
            f.write(json.dumps(cmd) + "\n")
        n = seq[0]
        return wait_for(lambda a: next((x for x in a if x.get("seq") == n), None), 20) or {}

    def call(pid, tool, args=None):
        r = ask(do="mcp", id=pid, method="tools/call",
                params={"name": tool, "arguments": args or {}})
        return r.get("reply", {}).get("result") or r.get("reply", {})

    def text_of(result):
        return "".join(c.get("text", "") for c in result.get("content", []))

    def ipc(display, request):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as c:
            c.settimeout(5)
            c.connect(os.path.join(runtime, f"waybox-{display}.sock"))
            c.sendall((json.dumps(request) + "\n").encode())
            buf = b""
            while not buf.endswith(b"\n"):
                chunk = c.recv(65536)
                if not chunk:
                    break
                buf += chunk
        return json.loads(buf)

    try:
        display = None
        for _ in range(100):
            time.sleep(0.05)
            s = [n for n in os.listdir(runtime) if n.startswith("wayland-") and not n.endswith(".lock")]
            if s:
                display = s[0]
                break
        if display is None:
            print("SKIP: headless backend did not bring up a display", file=sys.stderr)
            return SKIP
        if "built without Lua" in logtext():
            print("SKIP: Waybox built without Lua", file=sys.stderr)
            return SKIP
        hello = wait_for(lambda a: next((x["hello"] for x in a if "hello" in x), None))
        if not hello or hello.get("providers") is not True:
            failures.append(f"Hello: {hello}")

        # 1. the listing
        providers = ask(do="list").get("providers", [])
        ids = [p[0] for p in providers]
        if ids != [ID]:
            failures.append(f"ListProviders: {ids}")
        manifest = providers[0][1] if providers else ""
        digest = "sha256:" + hashlib.sha256(open(init, "rb").read()).hexdigest()
        for want in ("[Provider]", f"Id={ID}", "Mode=hosted", f"Script={init}",
                     f"ScriptDigest={digest}", "[Tool echo]", "Title=Echo some text",
                     "Sensitivity=read", "[Tool go-two]", "Sensitivity=act", "Reach=local",
                     "Description=Tools from the Lua script init.lua"):
            if want not in manifest.splitlines():
                failures.append(f"the manifest lacks {want!r}: {manifest}")
        text_section = manifest.split("[Tool text]")[-1].split("[Tool")[0]
        if "Untrusted=no" not in text_section or "Untrusted=yes" not in manifest:
            failures.append(f"untrusted as declared: {manifest}")
        if "can't name a provider" not in logtext():
            failures.append("a script whose name can't name a provider wasn't refused")

        # 2. opening
        r = ask(do="open", id="org.waybox.Waybox.script.nope")
        if r.get("error") != "org.freedesktop.DBus.Error.UnknownObject":
            failures.append(f"OpenProvider of an unknown Id: {r}")
        r = ask(do="open", id=ID)
        if not r.get("ok"):
            failures.append(f"OpenProvider: {r}")
        listed = ask(do="mcp", id=ID, method="tools/list").get("reply", {}).get("result", {})
        tools = {t["name"]: t for t in listed.get("tools", [])}
        if sorted(tools) != ["boom", "echo", "fail", "go-two", "huge", "lazy", "redo", "shared", "spin", "text"]:
            failures.append(f"tools/list: {sorted(tools)}")
        schema = tools.get("echo", {}).get("inputSchema", {})
        if schema.get("required") != ["text"] or schema.get("properties", {}).get("text") != {"type": "string"}:
            failures.append(f"echo's schema: {schema}")

        # 3. calls
        r = call(ID, "echo", {"text": "hi"})
        if r.get("structuredContent") != {"echoed": "hi", "desktop": 1} or r.get("isError"):
            failures.append(f"echo: {r}")
        elif json.loads(text_of(r)) != {"echoed": "hi", "desktop": 1}:
            failures.append(f"echo's text: {r}")
        r = call(ID, "text")
        if text_of(r) != "hello" or "structuredContent" in r or r.get("isError"):
            failures.append(f"text: {r}")
        r = call(ID, "fail")
        if not r.get("isError") or text_of(r) != "no luck":
            failures.append(f"fail: {r}")
        r = call(ID, "huge")
        if not r.get("isError") or "longer than 1048576 bytes" not in text_of(r):
            failures.append(f"huge: {str(r)[:300]}")
        r = call(ID, "boom")
        if not r.get("isError") or "kaboom" not in text_of(r) or "traceback" in text_of(r):
            failures.append(f"boom: {r}")
        for bad in ({}, {"text": 5}, {"text": "x", "more": 1}):
            r = call(ID, "echo", bad)
            if not r.get("isError") or "schema" not in text_of(r):
                failures.append(f"echo {bad}: {r}")
        r = call(ID, "go-two")
        if text_of(r) != "done" or call(ID, "echo", {"text": "x"}).get("structuredContent", {}).get("desktop") != 2:
            failures.append(f"go-two: {r}")

        # 4. the time budget
        for i in range(3):
            r = call(ID, "spin")
            if not r.get("isError") or "time budget" not in text_of(r):
                failures.append(f"spin {i}: {r}")
        r = call(ID, "spin")
        if not r.get("isError") or "turned off" not in text_of(r):
            failures.append(f"spin after three overruns: {r}")
        if call(ID, "text").get("isError"):
            failures.append("the other tools went with spin")

        # 5. the policy
        r = call(ID, "echo", {"text": "forbidden"})
        if not r.get("isError") or text_of(r) != "a script's policy refused it: not that word":
            failures.append(f"the policy on a script's tool: {r}")
        r = call("compositor", "get_version")
        if not r.get("isError") or text_of(r) != "a script's policy refused it":
            failures.append(f"the policy on the compositor's get_version: {r}")
        r = call("compositor", "list_desktops")
        if r.get("isError") or "desktops" not in r.get("structuredContent", {}):
            failures.append(f"list_desktops, which the policy allows: {r}")

        # 6. not from a callback
        if "late false" not in logtext() or "only while its script loads" not in logtext():
            failures.append("wb.mcp_tool from a timer wasn't refused")

        # 7. the code it loads
        def sha(name):
            return "sha256:" + hashlib.sha256(open(os.path.join(lib, name + ".lua"), "rb").read()).hexdigest()

        def loads_of(m):
            sec = m.split("[Loads]\n")[1].split("\n\n")[0] if "[Loads]\n" in m else ""
            return [l.split("=", 1)[1] for l in sec.splitlines() if l.startswith("File")]

        want = [f"{sha(n)} {os.path.join(lib, n + '.lua')}" for n in ("deep", "extra", "helper")]
        if loads_of(manifest) != want:
            failures.append(f"[Loads] as init.lua loaded: {loads_of(manifest)}")
        changes = [0]

        def changed():
            n = changes[0]
            if not wait_for(lambda a: len([x for x in a if x.get("event") == "ProvidersChanged"]) > n):
                return False
            changes[0] = len([x for x in answers() if x.get("event") == "ProvidersChanged"])
            return True

        def refused_then_listed(tool, name, how):
            r = call(ID, tool)
            if not r.get("isError") or f"isn't code these tools were approved with ({how})" not in text_of(r):
                failures.append(f"{tool}: {name}.lua, {how}, not refused: {r}")
            if not changed():
                failures.append(f"{tool}: no ProvidersChanged after it loaded {name}.lua")
            m = ask(do="list").get("providers", [[None, ""]])[0][1]
            if f"{sha(name)} {os.path.join(lib, name + '.lua')}" not in loads_of(m):
                failures.append(f"{tool}: {name}.lua not in the manifest: {loads_of(m)}")
            if not ask(do="open", id=ID).get("ok"):
                failures.append(f"{tool}: not opened again")

        if text_of(call(ID, "redo")) != "extra":
            failures.append("redo: extra.lua, loaded as approved, refused")
        refused_then_listed("lazy", "lazy", "not loaded then")
        if text_of(call(ID, "lazy")) != "lazy":
            failures.append("lazy: once listed, not loaded")
        refused_then_listed("shared", "shared", "not loaded then")
        with open(os.path.join(lib, "extra.lua"), "w") as f:
            f.write('return "extra, changed"\n')
        refused_then_listed("redo", "extra", "changed since")
        if text_of(call(ID, "redo")) != "extra, changed":
            failures.append("redo: once listed, the changed file not loaded")

        # 8. changed and reloaded
        with open(init, "a") as f:
            f.write('wb.mcp_tool{ name = "added", description = "New", sensitivity = "read", '
                    'run = function() return "new" end }\n')
        ipc(display, {"request": "action", "action": "Reconfigure"})
        if not changed():
            failures.append("no ProvidersChanged after the scripts reloaded")
        if not ask(do="eof", id=ID).get("eof"):
            failures.append("the old socket wasn't closed")
        providers = ask(do="list").get("providers", [])
        manifest2 = providers[0][1] if providers else ""
        digest2 = "sha256:" + hashlib.sha256(open(init, "rb").read()).hexdigest()
        if f"ScriptDigest={digest2}" not in manifest2.splitlines() or "[Tool added]" not in manifest2 \
                or digest2 == digest:
            failures.append(f"the manifest after the change: {manifest2}")
        if not ask(do="open", id=ID).get("ok") or text_of(call(ID, "added")) != "new":
            failures.append("the changed script's new tool, opened again")
        # (what its tools loaded in their runs: listed as it loads again,
        # kept for the next start, so the same files ask for nothing more)
        late = [f"{sha(n)} {os.path.join(lib, n + '.lua')}" for n in ("lazy", "shared")]
        if not all(l in loads_of(manifest2) for l in late):
            failures.append(f"reloaded: the files its tools loaded aren't listed: {loads_of(manifest2)}")
        try:
            kept = json.load(open(os.path.join(work, "state", "waybox", "script-loads.json")))
        except (OSError, ValueError) as e:
            kept = str(e)
        if not isinstance(kept, dict) or sorted(kept.get(init, [])) != sorted(
                os.path.join(lib, n + ".lua") for n in ("lazy", "shared")):
            failures.append(f"what its tools loaded, kept for the next start: {kept}")
        before = changes[0]
        if text_of(call(ID, "lazy")) != "lazy" or text_of(call(ID, "shared")) != "shared":
            failures.append("reloaded: a file its tools loaded before refused")
        time.sleep(0.5)
        if len([x for x in answers() if x.get("event") == "ProvidersChanged"]) != before:
            failures.append("reloaded: the same files changed its provider again")

        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            failures.append("waybox didn't exit on SIGTERM")
            proc.kill()
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        log.close()
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        print(open(log_path).read()[-6000:], file=sys.stderr)
        return 1
    print("agent script tools: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
