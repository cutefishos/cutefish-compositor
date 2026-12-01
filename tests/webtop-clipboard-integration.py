"""Verify host clipboard messages paste into a native Wayland browser."""
import base64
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
        await command("Runtime.evaluate", {"expression":
            "document.body.innerHTML='<textarea id=target></textarea>';document.getElementById('target').focus()"})
        await command("Page.bringToFront")
        async with websockets.connect("ws://127.0.0.1:8082/api/websockets", max_size=1048576) as control:
            async def drain():
                async for message in control:
                    pass
            reader = asyncio.create_task(drain())
            try:
                await asyncio.sleep(0.5)
                # Send only synthetic content, never read the user's clipboard.
                expected = "Portapapeles Cutefish: ñ á € 😀\nSegunda línea"
                await control.send("cw," + base64.b64encode(expected.encode()).decode())
                for _ in range(30):
                    await asyncio.sleep(0.2)
                    await command("Runtime.evaluate", {"expression": "document.getElementById('target').focus()"})
                    for message in ("kd,65507", "kd,118", "ku,118", "ku,65507"):
                        await control.send(message)
                    await asyncio.sleep(0.15)
                    result = await command("Runtime.evaluate", {"expression": "document.getElementById('target').value", "returnByValue": True})
                    if result["result"].get("value") == expected:
                        break
                    await command("Runtime.evaluate", {"expression": "document.getElementById('target').value=''"})
                else:
                    raise AssertionError("Selkies clipboard did not reach the native Wayland browser")
            finally:
                reader.cancel()
        await command("Browser.close")
        name = "Chrome proot" if proot else "Chromium"
        print(f"PASS: {name} pasted Selkies clipboard on Wayland (Unicode and multiline)")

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
