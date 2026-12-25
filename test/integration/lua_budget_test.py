#!/usr/bin/env python3
"""Integration test: a Lua script stopped at its time budget stays stopped,
and its functions are let go once.

init.lua's cases run one after the other, each in a timer of its own:

1. Endless loops that catch every error (pcall, xpcall and its handler,
   coroutines; in Lua 5.4 and 5.5 __gc and __close handlers too): each is
   stopped, nothing after it runs, and Waybox answers.
2. A script's own errors are still caught by pcall, xpcall and
   coroutine.wrap, and its __gc handlers run.
3. A "rules" policy that loops the same way: the window opens as Waybox
   decides.
4. Callbacks of programs and of a card stopped at the budget, their
   functions let go: those kept after them each run, once.
5. A program that closed its output before it ended, whose callback starts
   three more: every callback runs (no use after free, under ASan).

Skips (77) when Waybox was built without Lua, or without a headless display.

Usage: lua_budget_test.py <waybox> <touch_client>
"""
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import wbtest

SKIP = 77
RC = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <waybox><scripts budget="40"/></waybox>
</openbox_config>
"""
LUA = r"""
local new = _VERSION ~= "Lua 5.1"
local function forever() while true do end end
local loops = {
  {"pcall", function() while true do pcall(forever) end end},
  {"pcall-once", function() pcall(forever) end},
  {"xpcall", function() while true do xpcall(forever, forever) end end},
  {"xpcall-pcall", function() xpcall(forever, function() while true do pcall(forever) end end) end},
  {"wrap", function() while true do pcall(coroutine.wrap(function() pcall(forever) forever() end)) end end},
  {"resume", function()
    while true do
      coroutine.resume(coroutine.create(function() while true do pcall(forever) end end))
    end
  end},
  {"nested", function()
    local outer = coroutine.wrap(function()
      local inner = coroutine.create(function() while true do pcall(forever) end end)
      while true do coroutine.resume(inner) end
    end)
    while true do pcall(outer) end
  end},
  {"outer", function()
    coroutine.wrap(function()
      coroutine.resume(coroutine.create(forever))
      wb.log("went on: outer")
    end)()
  end},
  {"sort", function() pcall(table.sort, {3, 2, 1}, function() forever() end) end},
}
if new then
  loops[#loops + 1] = {"gc", function()
    setmetatable({}, {__gc = function() while true do pcall(forever) end end})
    collectgarbage()
  end}
  loops[#loops + 1] = {"close", load([[
    local forever = ...
    return function()
      while true do
        pcall(function()
          local x <close> = setmetatable({}, {__close = function() while true do pcall(forever) end end})
          forever()
        end)
      end
    end]])(forever)}
  loops[#loops + 1] = {"close-wrap", load([[
    local forever = ...
    return function()
      pcall(coroutine.wrap(function()
        local x <close> = setmetatable({}, {__close = function() while true do pcall(forever) end end})
        forever()
      end))
    end]])(forever)}
end

local at = 100
local function later(f) wb.timer(at, f) at = at + 60 end
for _, l in ipairs(loops) do
  later(function() wb.log("case " .. l[1]) l[2]() wb.log("went on: " .. l[1]) end)
end

later(function()
  local ok, e = pcall(error, "mine", 0)
  wb.log("own pcall " .. tostring(ok) .. " " .. e)
end)
later(function()
  local ok, e = xpcall(function() error("mine", 0) end, function(m) return "handled " .. m end)
  wb.log("own xpcall " .. tostring(ok) .. " " .. e)
end)
later(function()
  local f = coroutine.wrap(function(a) local b = coroutine.yield(a + 1) error("mine " .. b, 0) end)
  local one = f(1)
  local ok, e = pcall(f, 5)
  wb.log("own wrap " .. one .. " " .. tostring(ok) .. " " .. (e:match("mine 5") or e))
end)
if new then
  later(function()
    setmetatable({}, {__gc = function() wb.log("own gc ran") end})
    collectgarbage()
  end)
end

wb.policy("rules", function() while true do pcall(forever) end end)

-- 5.
local function reaping()
  wb.spawn("exec >&-; sleep 0.2", function()
    local n = 0
    for i = 1, 3 do
      wb.spawn("exec true", function()
        wb.log("started " .. i)
        n = n + 1
        if n == 3 then wb.timer(50, function() wb.log("cases done") end) end
      end)
    end
    wb.log("starter called")
  end)
end

-- 4. (each step starts the next: opening the first card can take seconds,
-- its fonts looked up)
local slow, steps = 0, {}
local function stopped()
  slow = slow + 1
  wb.log("slow " .. slow)
  wb.timer(50, steps[slow])
  forever()
end
steps[1] = function() wb.spawn("exec true", stopped) end
steps[2] = function() wb.card{title = "Timed", ms = 50, on_answer = stopped} end
steps[3] = steps[1]
steps[4] = function()
  for i = 1, 6 do wb.timer(50, function() wb.log("kept " .. i) end) end
  wb.timer(200, reaping)
end
later(steps[1])
wb.log("loops " .. #loops .. " " .. tostring(new))
"""


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(2)
    waybox, client = sys.argv[1:]
    workdir = tempfile.mkdtemp(prefix="waybox-luabudget-", dir="/tmp")
    try:
        return run(waybox, client, workdir)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


def run(waybox, client, workdir):
    cfg = os.path.join(workdir, "config")
    os.makedirs(os.path.join(cfg, "waybox"))
    with open(os.path.join(cfg, "waybox", "rc.xml"), "w") as f:
        f.write(RC)
    with open(os.path.join(cfg, "waybox", "init.lua"), "w") as f:
        f.write(LUA)
    runtime = os.path.join(workdir, "run")
    os.makedirs(runtime, 0o700)
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
               XDG_RUNTIME_DIR=runtime, XDG_CONFIG_HOME=cfg, WB_RC_XML="", WB_MENU_XML="",
               ASAN_OPTIONS=("detect_leaks=1:" if sys.platform.startswith("linux") else "")
               + "exitcode=99")
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DISPLAY", None)
    log_path = os.path.join(workdir, "waybox.log")
    log = open(log_path, "w")
    proc = wbtest.reap_on_exit(subprocess.Popen([waybox, "--debug"], env=env, stdout=log,
                                                stderr=subprocess.STDOUT))
    failures = []

    def text():
        with open(log_path, errors="replace") as f:
            return f.read()

    def wait_for(pred, timeout):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if pred():
                return True
            if proc.poll() is not None:
                return False
            time.sleep(0.05)
        return False

    def socket_name():
        return next((n for n in os.listdir(runtime)
                     if n.startswith("wayland-") and not n.endswith(".lock")
                     and os.path.exists(os.path.join(runtime, f"waybox-{n}.sock"))), None)

    if not wait_for(lambda: "wb-script: loops " in text() and socket_name(), 10):
        proc.kill()
        proc.wait()
        log.close()
        print("SKIP: no Lua (or no headless display)", file=sys.stderr)
        return SKIP
    sock = socket_name()
    count, new = re.search(r"wb-script: loops (\d+) (\w+)", text()).groups()

    def windows():
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as c:
            c.settimeout(5)
            c.connect(os.path.join(runtime, f"waybox-{sock}.sock"))
            c.sendall((json.dumps({"request": "get_windows"}) + "\n").encode())
            buf = b""
            while not buf.endswith(b"\n"):
                chunk = c.recv(65536)
                if not chunk:
                    break
                buf += chunk
        return json.loads(buf)["windows"]

    try:
        # 3. (meanwhile)
        wbtest.reap_on_exit(subprocess.Popen([client, "no"], env=dict(env, WAYLAND_DISPLAY=sock),
                                             stdout=subprocess.DEVNULL))
        if not wait_for(lambda: "wb-script: cases done" in text(), 20):
            last = re.findall(r"wb-script: (.*)", text())[-1:]
            failures.append(f"the cases didn't all run (the last logged: {last})")
        elif not any(w["app_id"] == "touch-no" for w in windows()):
            failures.append("the window whose rules policy was stopped isn't open")
    except OSError as e:
        failures.append(f"no answer: {type(e).__name__}: {e}")
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            failures.append("waybox hung")
        log.close()

    t = text()
    said = re.findall(r"wb-script: (.*)", t)
    # 1. (each case's stop logged before the next begins)
    cases = re.split(r"wb-script: case ", t)[1:]
    if len(cases) != int(count):
        failures.append(f"{len(cases)} of {count} loops ran")
    for c in cases:
        if "wb-script error in a timer: " not in c or "took longer than its time budget" not in c:
            failures.append(f"the loop in {c.split()[0]} wasn't stopped")
    for line in said:
        if line.startswith("went on: "):
            failures.append(f"a stopped script {line}")
    # 2.
    want = ["own pcall false mine", "own xpcall false handled mine", "own wrap 2 false mine 5"]
    if new == "true":
        want.append("own gc ran")
    # 4., 5.
    want += [f"slow {n}" for n in (1, 2, 3, 4)] + [f"kept {n}" for n in range(1, 7)]
    want += ["starter called"] + [f"started {n}" for n in (1, 2, 3)]
    for w in want:
        if said.count(w) != 1:
            failures.append(f"\"{w}\" logged {said.count(w)} times, not once")
    if "error in the rules policy" not in t and "error in a rules" not in t and \
            not re.search(r"wb-script error in .*rules.*took longer", t):
        failures.append("the rules policy wasn't stopped")
    if "wb-script: its guards" in t:
        failures.append("what keeps a stop from being caught didn't load")
    if proc.returncode != 0:
        failures.append(f"waybox exit status {proc.returncode}")
    if any(s in t for s in ("Sanitizer", "Assertion", "runtime error")):
        failures.append("sanitizer/assert output")
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        sys.stderr.write(t[-4000:])
        return 1
    print("integration lua_budget: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
