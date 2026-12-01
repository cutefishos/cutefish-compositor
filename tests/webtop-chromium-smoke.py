"""Run inside the started container with /lsiopy/bin/python3 and the abc user."""
import asyncio
import json
import os
from pathlib import Path
import shutil
import signal
import sys
import subprocess
import tempfile
import time
import urllib.parse
import urllib.request
import websockets

profile = tempfile.mkdtemp(prefix="chromium-webtop-test-")
log = tempfile.TemporaryFile(mode="w+")
proot = "--proot" in sys.argv
launcher = ["selkies-proot", "run", "chrome"] if proot else ["chromium"]
process = subprocess.Popen(launcher + [ "--user-data-dir=" + profile, "--enable-automation",
    "--no-first-run", "--no-default-browser-check", "--remote-debugging-address=127.0.0.1", "--remote-debugging-port=9223",
    "about:blank",
], stdout=log, stderr=log, start_new_session=True)

async def check(target):
    async with websockets.connect(target["webSocketDebuggerUrl"], max_size=10 * 1024 * 1024) as socket:
        sequence = 0
        async def command(method, params=None):
            nonlocal sequence
            sequence += 1
            await socket.send(json.dumps({"id": sequence, "method": method, "params": params or {}}))
            while True:
                reply = json.loads(await asyncio.wait_for(socket.recv(), 10))
                if reply.get("id") == sequence:
                    if "error" in reply:
                        raise RuntimeError(reply["error"])
                    return reply.get("result", {})
        args = (await command("Browser.getBrowserCommandLine"))["arguments"]
        assert "--user-data-dir=" + profile in args, "Debug port belongs to a different browser"
        assert "--no-sandbox" in args, "Missing automatic container sandbox workaround"
        assert "--ozone-platform=wayland" in args, "Chromium is not using native Wayland"
        html = "<title>Chromium Webtop</title><body>Chromium Wayland OK</body>"
        await command("Page.navigate", {"url": "data:text/html," + urllib.parse.quote(html)})
        for _ in range(20):
            result = await command("Runtime.evaluate", {
                "expression": "document.body && document.body.innerText", "returnByValue": True})
            if result["result"].get("value") == "Chromium Wayland OK":
                break
            await asyncio.sleep(0.25)
        else:
            raise AssertionError("Chromium renderer did not load the test page")
        await command("Browser.close")
        name = "Chrome proot" if proot else "Chromium"
        print(f"PASS: {name} GUI rendered a page on Wayland; container flags applied automatically")

try:
    target = None
    for _ in range(40):
        if process.poll() is not None and not proot:
            raise RuntimeError("Chromium exited before opening its window")
        try:
            with urllib.request.urlopen("http://127.0.0.1:9223/json/list", timeout=1) as response:
                target = next(t for t in json.load(response) if t.get("type") == "page")
            break
        except (OSError, StopIteration):
            time.sleep(0.25)
    if not target:
        raise RuntimeError("Chromium did not start")
    asyncio.run(check(target))
except Exception:
    log.seek(0)
    print(log.read()[-5000:])
    raise
finally:
    if process.poll() is None:
        try:
            process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGTERM)
            try:
                process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait()
    # proot-apps may detach after launch when its relay is already active.
    try:
        os.killpg(process.pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    log.close()
    shutil.rmtree(profile, ignore_errors=True)
