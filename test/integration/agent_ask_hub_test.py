#!/usr/bin/env python3
"""Integration test: "Ask AI about this window" end to end (doc/agent-tools.md,
"Asking about a window"), with the real hub: Waybox in Xvfb (physical input
through XTEST), a binding "laptop" at "safe" (capture off), two windows.

1. AskWith=started ([Ask started]: a command, ask_assistant.py): the hub
   offers it, the window menu shows it; choosing it (Alt+Space) starts the
   command with the question naming the window and a one-time ticket;
2. that assistant, at "safe", is offered capture_window while its grant
   lasts, captures the window asked about, and is refused another;
3. the ticket used again (a second connection with it): no grant;
4. AskWith=shared (AskShared=true): no ticket; the binding's connections
   capture that window (an unbound one can't);
4b. a private window (the user's rule): asking shows Waybox's card first;
   Cancel starts nothing; Share It starts the assistant, which captures
   it; a binding at "full" (no ask) still can't; "don't ask again for this
   app" writes AskPrivate= and the app's next window asks without a card;
   with a line in the settings that means nothing (it stays), and with
   the settings the system's alone (agent tools stay on);
5. the stop key: the grant is gone; a private window's card up is closed
   by it, its answer not taken for the next one's;
5c. UserSettings=ignore in the system's file: the user's Enabled=,
   StopKey= and AskPrivate= don't count, "don't ask again" isn't offered,
   nor kept when the card was up before;
6. the hub dying with one of Waybox's own cards up (a private window's,
   the resume card): it's shown again when next asked for.

Skips (exit 77) without Xvfb, python3-xlib, or a headless display.

Usage: agent_ask_hub_test.py <waybox> <hub> <shim> <dialog_client>
"""
import base64
import hashlib
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import wbtest

SKIP = 77
HERE = os.path.dirname(os.path.abspath(__file__))
META = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}}
TOKEN = "wb-ask-hub-test-token-0123456789abcdefABCDEF"
TOKEN_FULL = "wb-ask-hub-test-token-full-0123456789abcdef"


def main():
    waybox, hub, shim, dialog_client = (os.path.abspath(a) for a in sys.argv[1:5])
    if shutil.which("Xvfb") is None:
        print("SKIP: Xvfb not found", file=sys.stderr)
        return SKIP
    try:
        from Xlib import X, XK, display as xdisplay
        from Xlib.ext import xtest
    except ImportError:
        print("SKIP: python3-xlib not found", file=sys.stderr)
        return SKIP
    work = tempfile.mkdtemp(prefix="waybox-askhub-", dir="/tmp")
    run = os.path.join(work, "run")
    os.makedirs(run, 0o700)
    tools = os.path.join(work, "config", "agents", "tools")
    os.makedirs(os.path.join(tools, "tokens"), 0o700)
    token_file = os.path.join(tools, "tokens", "laptop.token")
    with open(token_file, "w") as f:
        f.write(TOKEN + "\n")
    os.chmod(token_file, 0o600)
    state = os.path.join(work, "state", "agents", "tools")
    os.makedirs(state)
    full_token_file = os.path.join(tools, "tokens", "desk.token")
    with open(full_token_file, "w") as f:
        f.write(TOKEN_FULL + "\n")
    os.chmod(full_token_file, 0o600)
    with open(os.path.join(state, "bindings.ini"), "w") as f:
        f.write(f"[Binding sha256:{hashlib.sha256(TOKEN.encode()).hexdigest()}]\nProfile=safe\n"
                f"Label=laptop\nTokenFile={token_file}\nRemote=false\nCreated=1\n\n"
                f"[Binding sha256:{hashlib.sha256(TOKEN_FULL.encode()).hexdigest()}]\nProfile=full\n"
                f"Label=desk\nTokenFile={full_token_file}\nRemote=false\nCreated=2\n")
    os.makedirs(os.path.join(work, "config", "waybox"))
    with open(os.path.join(work, "config", "waybox", "rc.xml"), "w") as f:
        f.write('<openbox_config xmlns="http://openbox.org/3.4/rc"><keyboard>'
                '<keybind key="A-space"><action name="ShowMenu"><menu>client-menu</menu>'
                '</action></keybind></keyboard><applications><application class="secret">'
                '<private>yes</private></application></applications></openbox_config>\n')
    started_out = os.path.join(work, "started.json")
    shared_mark = os.path.join(work, "shared-started")
    settings = os.path.join(tools, "settings.ini")

    def write_settings(ask_with, shared_ask=f"touch {shared_mark} %q"):
        with open(settings + ".new", "w") as f:
            f.write("[Agent Tools]\nEnabled=true\nPreset=safe\n"
                    f"AskWith={ask_with}\n\n"
                    f"[Ask started]\nBinding=laptop\n"
                    f"Ask={sys.executable} {os.path.join(HERE, 'ask_assistant.py')} {started_out} "
                    f"{shim} {token_file} %q\n\n"
                    f"[Ask shared]\nBinding=laptop\nAskShared=true\nAsk={shared_ask}\n")
        os.replace(settings + ".new", settings)
    write_settings("started")

    xvfb, x_display = wbtest.start_xvfb(["-screen", "0", "1600x1000x24", "-nolisten", "tcp",
                                         "-noreset"], stdout=subprocess.DEVNULL,
                                        stderr=subprocess.DEVNULL)
    d = None
    for _ in range(30):
        try:
            d = xdisplay.Display(x_display)
            break
        except Exception:
            time.sleep(0.1)
    if d is None:
        wbtest.stop_xvfb(xvfb)
        print("SKIP: could not connect to Xvfb", file=sys.stderr)
        return SKIP

    env = dict(os.environ, DISPLAY=x_display, WLR_BACKENDS="x11", WLR_RENDERER="pixman",
               WLR_X11_OUTPUTS="1", XDG_RUNTIME_DIR=run,
               XDG_CONFIG_HOME=os.path.join(work, "config"), XDG_CONFIG_DIRS=os.path.join(work, "etc"),
               XDG_DATA_HOME=os.path.join(work, "data"), XDG_STATE_HOME=os.path.join(work, "state"),
               XDG_DATA_DIRS=os.path.join(HERE, "..", "..", "data"),
               WB_RC_XML="", WB_MENU_XML="", WAYBOX_AGENT_HUB=hub)
    for k in ("WAYLAND_DISPLAY", "WAYBOX_SOCK", "WAYBOX_PID", "AGENT_TOOLS_SOCKET", "AGENT_TOOLS_ASK"):
        env.pop(k, None)
    log_path = os.path.join(work, "waybox.log")
    log = open(log_path, "w")
    proc = subprocess.Popen([waybox, "--debug"], env=env, stdout=log, stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)
    procs = []
    failures = []

    def text():
        with open(log_path, errors="replace") as f:
            return f.read()

    def wait_for(pred, timeout=10.0):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.05)
        return pred()

    def settle(pause):
        """A card just opened is on the screen (its input pause starts there, not as it's laid
        out), then `pause` s for the pause to pass. With no new card: only the wait."""
        wait_for(lambda: text().rfind("wb-ask seen ") > text().rfind("wb-ask open ") or
                 "wb-ask open " not in text(), 3)
        time.sleep(pause)

    def key(name):
        code = d.keysym_to_keycode(XK.string_to_keysym(name))
        xtest.fake_input(d, X.KeyPress, code)
        xtest.fake_input(d, X.KeyRelease, code)
        d.sync()
        time.sleep(0.08)

    def combo(mod, name):
        mc = d.keysym_to_keycode(XK.string_to_keysym(mod))
        kc = d.keysym_to_keycode(XK.string_to_keysym(name))
        for k, down in ((mc, True), (kc, True), (kc, False), (mc, False)):
            xtest.fake_input(d, X.KeyPress if down else X.KeyRelease, k)
        d.sync()
        time.sleep(0.1)

    def agent(requests, token=True, ticket=None, tok=None, lower=()):
        lines = [{"jsonrpc": "2.0", "id": i, "method": m, "params": dict(p, _meta=META)}
                 for i, (m, p) in enumerate(requests)]
        e = dict(wenv)
        if ticket:
            e["AGENT_TOOLS_ASK"] = ticket
        r = subprocess.run([shim] + (["--token-file", tok or token_file] if token else []) +
                           [a for l in lower for a in ("--lower", l)], env=e, timeout=20,
                           capture_output=True, text=True, input="".join(json.dumps(l) + "\n" for l in lines))
        return {m["id"]: m for m in map(json.loads, r.stdout.splitlines()) if "id" in m}

    def captured(r):
        for c in r.get("result", {}).get("content", []):
            if c.get("type") == "image":
                return base64.b64decode(c["data"])[:8] == b"\x89PNG\r\n\x1a\n"
        return False

    def choose_the_ask():
        combo("Alt_L", "space")
        time.sleep(0.3)
        for _ in range(3):
            key("Up")
        key("Return")

    try:
        sock = None
        for _ in range(100):
            time.sleep(0.05)
            s = [n for n in os.listdir(run) if n.startswith("wayland-") and not n.endswith(".lock")]
            if s:
                sock = s[0]
                break
        if sock is None:
            print("SKIP: no display", file=sys.stderr)
            return SKIP
        wenv = dict(env, WAYLAND_DISPLAY=sock)
        if not wait_for(lambda: "wb-ask-offers 1" in text(), 15):
            failures.append("the hub didn't offer the ask")
            raise StopIteration
        windows = []
        for name in ("other", "askme"):
            w = subprocess.Popen([dialog_client, "export", name], env=wenv, stdin=subprocess.PIPE,
                                 stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
            procs.append(w)
            windows.append(w)
            if not wait_for(lambda name=name: f"wb-geom mapped" in text() and name in text(), 5):
                failures.append(f"{name} didn't show")
        settle(0.6)
        # 1, 2
        choose_the_ask()
        if not wait_for(lambda: os.path.exists(started_out), 20):
            failures.append("the started assistant didn't report")
            raise StopIteration
        got = json.load(open(started_out))
        if not got["ticket"] or not got["window"]:
            failures.append(f"started without a ticket or a window: {got}")
        if "desktop__capture_window" not in got["tools"]:
            failures.append(f"capture not offered during the grant (safe): {got['tools']}")
        if not captured(got["asked"]):
            failures.append(f"the window asked about wasn't captured: {str(got['asked'])[:300]}")
        if captured(got["other"]) or "Only the window" not in json.dumps(got["other"]):
            failures.append(f"another window: {str(got['other'])[:300]}")
        # 3 (the ticket again, on another connection: nothing)
        tickets = [l for l in text().splitlines() if "an ask ticket that isn't good" in l]
        r = agent([("tools/list", {})], ticket="0" * 32)
        names = [t["name"] for t in r.get(0, {}).get("result", {}).get("tools", [])]
        if "desktop__capture_window" in names or \
                len([l for l in text().splitlines() if "an ask ticket that isn't good" in l]) <= len(tickets):
            failures.append(f"a ticket not good still granted: {names}")
        # 4a (shared, its command not there: nothing started, so no grant)
        window = got["window"]
        offers = text().count("wb-ask-offers 1")
        write_settings("shared", os.path.join(work, "no-such-assistant") + " %q")
        wait_for(lambda: text().count("wb-ask-offers 1") > offers, 10)
        time.sleep(0.3)
        choose_the_ask()
        if not wait_for(lambda: "asks: shared couldn't be started" in text(), 5):
            failures.append(f"a shared ask that can't start: {text()[-800:]}")
        r = agent([("tools/call", {"name": "desktop__capture_window", "arguments": {"window": window}})])
        if captured(r.get(0, {})):
            failures.append("a shared ask that didn't start still granted the window")
        # 4 (shared: the binding's connections, not an unbound one)
        offers = text().count("wb-ask-offers 1")
        write_settings("shared")
        wait_for(lambda: text().count("wb-ask-offers 1") > offers, 10)
        time.sleep(0.3)
        choose_the_ask()
        if not wait_for(lambda: os.path.exists(shared_mark), 10):
            failures.append("the shared ask's command didn't run")
        wait_for(lambda: "asks: shared for window" in text(), 5)
        r = agent([("tools/call", {"name": "desktop__capture_window", "arguments": {"window": window}})])
        if not captured(r.get(0, {})):
            failures.append(f"shared: the binding couldn't capture the window: {str(r)[:300]}")
        r = agent([("tools/call", {"name": "desktop__capture_window", "arguments": {"window": window}})],
                  lower=["capture=off"])
        if captured(r.get(0, {})):
            failures.append("shared: a connection lowered to no capture captured the window")
        r = agent([("tools/call", {"name": "desktop__capture_window", "arguments": {"window": window}})],
                  token=False)
        if captured(r.get(0, {})):
            failures.append("shared: an unbound connection captured the window")
        # 4b (a private window)
        offers = text().count("wb-ask-offers 1")
        write_settings("started")
        wait_for(lambda: text().count("wb-ask-offers 1") > offers, 10)
        secret = subprocess.Popen([dialog_client, "export", "secret"], env=wenv, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        procs.append(secret)
        wait_for(lambda: text().count("wb-geom mapped") >= 3, 5)
        settle(0.6)
        os.remove(started_out)
        choose_the_ask()
        if not wait_for(lambda: "wb-ask-private shown" in text(), 5):
            failures.append("asking about a private window showed no card")
        settle(0.8)
        key("Escape")
        wait_for(lambda: "wb-ask-private answered deny" in text(), 5)
        time.sleep(1.0)
        if os.path.exists(started_out):
            failures.append("Cancel still started the assistant")
        choose_the_ask()
        wait_for(lambda: text().count("wb-ask-private shown") >= 2, 5)
        settle(0.8)
        key("Right")
        key("Return")
        if not wait_for(lambda: os.path.exists(started_out), 20):
            failures.append(f"Share It didn't start the assistant: {text()[-1500:]}")
        else:
            got = json.load(open(started_out))
            if not captured(got["asked"]):
                failures.append(f"the shared private window wasn't captured: {str(got['asked'])[:300]}")
            # (desk, at full, may capture unasked: but this window only for an ask)
            r = agent([("tools/call", {"name": "desktop__capture_window",
                                       "arguments": {"window": got["window"]}})], tok=full_token_file)
            if captured(r.get(0, {})) or "private window" not in json.dumps(r):
                failures.append(f"a private window captured outside an ask: {str(r)[:300]}")
        # (asked again about it: Share It was for that ask alone, so its card again)
        n = text().count("wb-ask-private shown")
        choose_the_ask()
        if not wait_for(lambda: text().count("wb-ask-private shown") > n, 5):
            failures.append("Share It spared the next ask its card")
        time.sleep(1.8)  # (shown after the "Shared" notice, then its input pause)
        key("Escape")
        wait_for(lambda: text().count("wb-ask-private answered deny") >= 2, 5)
        time.sleep(1.0)
        secret2 = subprocess.Popen([dialog_client, "export", "secret"], env=wenv, stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        procs.append(secret2)
        wait_for(lambda: text().count("wb-geom mapped") >= 4, 5)
        settle(0.6)
        choose_the_ask()
        wait_for(lambda: text().count("wb-ask-private shown") >= 4, 5)
        settle(0.8)
        # (a line that means nothing, and comments: all kept)
        before = open(settings).read()
        odd = before.replace("Preset=safe\n", "Preset=safe\na line that is no key\n# mine\n")
        with open(settings, "w") as f:
            f.write(odd)
        key("Right")
        key("Right")
        key("Return")
        wait_for(lambda: "wb-ask-private remembered secret" in text(), 5)
        now = open(settings).read()
        if "AskPrivate=secret\n" not in now or now.replace("AskPrivate=secret\n", "") != odd:
            failures.append(f"don't ask again for this app: {now}")
        shown = text().count("wb-ask-private shown")
        os.remove(started_out) if os.path.exists(started_out) else None
        # (a window of that app not shared before: only the setting spares it)
        secret3 = subprocess.Popen([dialog_client, "export", "secret"], env=wenv, stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        procs.append(secret3)
        wait_for(lambda: text().count("wb-geom mapped") >= 5, 5)
        settle(0.6)
        choose_the_ask()
        if not wait_for(lambda: os.path.exists(started_out), 20) or text().count("wb-ask-private shown") != shown:
            failures.append("the app's window still asked after don't ask again")
        # 5 (the stop key: grants gone)
        combo("Super_L", "Escape")
        wait_for(lambda: "changed AssistantsStopped=true" in text(), 5)
        r = agent([("tools/list", {})])
        if "desktop__capture_window" in [t["name"] for t in r.get(0, {}).get("result", {}).get("tools", [])]:
            failures.append("the grant outlived the stop key")

        # (resumed, for what follows)
        def resume():
            n = text().count("wb-ask open 0 confirm resume")
            combo("Super_L", "Escape")
            if not wait_for(lambda: text().count("wb-ask open 0 confirm resume") > n, 5):
                return False
            settle(0.8)
            n = text().count("wb-agents resumed")
            key("Right")
            key("Return")
            return wait_for(lambda: text().count("wb-agents resumed") > n, 5)

        def kill_hub():
            hubs = re.findall(r"started the hub \((\d+)\)", text())
            offers = text().count("wb-ask-offers 1")
            if hubs and int(hubs[-1]) > 1:
                try:
                    os.kill(int(hubs[-1]), signal.SIGKILL)
                except ProcessLookupError:
                    failures.append("the hub had gone already")
            if not wait_for(lambda: len(re.findall(r"started the hub \(", text())) > len(hubs), 15):
                failures.append("the hub wasn't started again")
            wait_for(lambda: text().count("wb-ask-offers 1") > offers, 15)
            settle(0.5)

        def private_card():
            n = text().count("wb-ask-private shown")
            choose_the_ask()
            return wait_for(lambda: text().count("wb-ask-private shown") > n, 8)

        # 9 (the settings are the system's, the user has none: the answer kept
        # in a file of the user's own doesn't turn agent tools off)
        if not resume():
            failures.append("not resumed")
        sysfile = os.path.join(work, "etc", "agents", "tools", "settings.ini")
        os.makedirs(os.path.dirname(sysfile))
        shutil.copy(settings, sysfile)
        with open(sysfile, "w") as f:
            f.write(before.replace("[Agent Tools]\n", "[Agent Tools]\nAskPrivate=org.example.Other\n"))
        offers = text().count("wb-ask-offers 1")
        os.remove(settings)
        wait_for(lambda: text().count("wb-ask-offers 1") > offers, 10)
        time.sleep(1.5)
        if not private_card():
            failures.append("the system's settings: no card for a private window")
        n = text().count("wb-ask-private remembered secret")
        settle(0.8)
        key("Right")
        key("Right")
        key("Return")
        wait_for(lambda: text().count("wb-ask-private remembered secret") > n, 5)
        now = open(settings).read() if os.path.exists(settings) else ""
        if now != "[Agent Tools]\nAskPrivate=org.example.Other;secret\n":
            failures.append(f"the user's own file, made for the answer: {now!r}")
        proc.send_signal(signal.SIGUSR2)  # (Reconfigure)
        if wait_for(lambda: "agent tools: turned off" in text(), 3):
            failures.append("keeping the answer turned agent tools off")
        # (a file that's there but can't be read: not replaced, the user told)
        os.remove(settings)
        time.sleep(1.5)
        if not private_card():
            failures.append("no card once the answer was forgotten")
        os.mkdir(settings)
        settle(0.8)
        key("Right")
        key("Right")
        key("Return")
        if not wait_for(lambda: "settings.ini can't be read" in text(), 5) or not os.path.isdir(settings):
            failures.append("settings that can't be read were replaced, or nothing said")
        os.rmdir(settings)
        time.sleep(2.5)  # (its outcome shown, the settings settled)
        # 10 (UserSettings=ignore set under a private window's card: the
        # answer isn't kept)
        if not private_card():
            failures.append("no card before the settings were managed")
        ours = open(sysfile).read()

        def write_system(text):
            with open(sysfile + ".new", "w") as f:
                f.write(text)
            os.replace(sysfile + ".new", sysfile)
        write_system(ours.replace("[Agent Tools]\n", "[Agent Tools]\nUserSettings=ignore\n"))
        settle(0.8)
        key("Right")
        key("Right")
        key("Return")
        if not wait_for(lambda: "your settings are ignored here: " + sysfile in text(), 5) \
                or os.path.exists(settings):
            failures.append("don't ask again was kept in settings that are ignored, or nothing said")
        time.sleep(2.5)
        # (then the user's file isn't read: agent tools stay on, the stop key
        # as it was, private windows asked about, "don't ask again" not
        # offered)
        theirs = "[Agent Tools]\nEnabled=false\nStopKey=Super+F9\nAskPrivate=any\n"
        with open(settings, "w") as f:
            f.write(theirs)
        proc.send_signal(signal.SIGUSR2)  # (Reconfigure)
        if not wait_for(lambda: "agent tools: the user's settings.ini is ignored: " + sysfile in text(), 5):
            failures.append("ignoring the user's settings isn't logged")
        if wait_for(lambda: "agent tools: turned off" in text(), 2):
            failures.append("ignored settings turned agent tools off")
        elif not private_card():
            failures.append("ignored settings' AskPrivate= counted")
        else:
            cards = re.findall(r"wb-ask queued 0 lines=\d+ scopes=(\d+)", text())
            if cards[-2:] != ["3", "1"]:
                failures.append(f"the answers offered, before and with ignored settings: {cards[-2:]}")
            settle(0.8)
            combo("Super_L", "Escape")
            if not wait_for(lambda: "wb-ask closed 0 (stopped)" in text(), 5):
                failures.append("ignored settings' StopKey= counted")
            if not resume():
                failures.append("not resumed (managed)")
        if open(settings).read() != theirs:
            failures.append(f"ignored settings were written: {open(settings).read()!r}")
        write_system(ours)
        os.remove(settings)
        proc.send_signal(signal.SIGUSR2)
        time.sleep(2.0)
        # 6 (a private window's card)
        if not private_card():
            failures.append("no card before the hub died")
        kill_hub()
        # 5b (stopped under a private window's card)
        stops = text().count("wb-ask closed 0 (stopped)")
        if not private_card():
            failures.append("a private window's card wasn't shown again after the hub died under it")
        settle(0.8)
        combo("Super_L", "Escape")
        if not wait_for(lambda: text().count("wb-ask closed 0 (stopped)") >= stops + 1, 5):
            failures.append("a private window's card stayed after the stop key")
        # 6 (the resume card)
        n = text().count("wb-ask open 0 confirm resume")
        combo("Super_L", "Escape")
        if not wait_for(lambda: text().count("wb-ask open 0 confirm resume") > n, 5):
            failures.append("no resume card")
        kill_hub()
        if not resume():
            failures.append("the resume card wasn't shown again after the hub died under it")
    except StopIteration:
        pass
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
        wbtest.stop_xvfb(xvfb)
        log.close()
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print("the hub:", *re.findall(r"^.*(?:the hub|wb-ask-offers).*$", text(), re.M), sep="\n  ", file=sys.stderr)
        print(text()[-3000:], file=sys.stderr)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
