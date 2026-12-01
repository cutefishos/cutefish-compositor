#!/usr/bin/env python3
"""Run against crystal-glass-tests under a private dbus-run-session and HOME."""
import json
import os
from pathlib import Path
import subprocess
import sys

binary = str(Path(sys.argv[1]).resolve())
config = Path(os.environ['XDG_CONFIG_HOME']) / 'cutefish/crystal-glass.json'
config.parent.mkdir(parents=True, exist_ok=True)
for content in (None, '{invalid', '{"blur":101}', '{"enabled":"yes"}', '{"blur":25,"enabled":true}'):
    if content is None:
        config.unlink(missing_ok=True)
    else:
        config.write_text(content)
    subprocess.run([binary, '--check-defaults'], check=True)
subprocess.run([binary], check=True)
server = subprocess.Popen([binary, '--serve'], stdout=subprocess.PIPE, text=True)
try:
    assert server.stdout.readline().strip() == 'READY'
    def call(method, *args):
        return subprocess.check_output([
            'gdbus', 'call', '--session', '--dest', 'org.cutefish.CrystalGlass',
            '--object-path', '/org/cutefish/CrystalGlass', '--method',
            'org.cutefish.CrystalGlass.' + method, *args], text=True).strip()
    assert call('UpdateSettings', '{"blur":75,"transparency":35}') == '(true,)'
    saved = json.loads(config.read_text())
    assert saved['blur'] == 75 and saved['transparency'] == 35
    assert '75' in call('GetSettings')
    assert call('UpdateSettings', '{"blur":101,"transparency":15}') == '(false,)'
    assert json.loads(config.read_text()) == saved  # Transactional rejection.
    assert call('UpdateSettings', '{"backgroundOnly":false}') == '(true,)'
    assert json.loads(config.read_text())['backgroundOnly'] is False
    assert call('UpdateSettings', '{"backgroundOnly":1}') == '(false,)'
    assert call('UpdateSettings', '{"backgroundOnly":true}') == '(true,)'
    assert call('UpdateSettings', '{"material":false}') == '(true,)'
    assert call('Reset') == '(true,)'
    restored = json.loads(config.read_text())
    assert restored['blur'] == 25 and restored['material'] is True and restored['backgroundOnly'] is True
    # Persistence across process restart, without reusing static state.
    assert call('UpdateSettings', '{"blur":67}') == '(true,)'
finally:
    server.terminate()
    server.wait(timeout=10)
legacy = json.loads(config.read_text())
legacy['chromiumIntegration'] = True
config.write_text(json.dumps(legacy))
server = subprocess.Popen([binary, '--serve'], stdout=subprocess.PIPE, text=True)
try:
    assert server.stdout.readline().strip() == 'READY'
    assert 'chromiumIntegration' not in call('GetSettings')
    assert call('UpdateSettings', '{"chromiumIntegration":true}') == '(false,)'
    assert '67' in call('GetSettings')
finally:
    server.terminate()
    server.wait(timeout=10)
print('D-Bus, atomic validation, persistent defaults and process restart: passed')
