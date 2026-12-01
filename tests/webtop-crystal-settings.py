#!/usr/bin/env python3
"""Run as abc in a disposable Webtop container; changes that test session's settings."""
import ast
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
import urllib.request

pid = subprocess.check_output(['pgrep','-u',str(os.getuid()),'-f','^/usr/bin/cutefish-compositor '],text=True).split()[0]
env = os.environ.copy()
for entry in Path('/proc',pid,'environ').read_bytes().split(b'\0'):
    if b'=' in entry:
        key,value = entry.split(b'=',1)
        if key in (b'DBUS_SESSION_BUS_ADDRESS',b'WAYLAND_DISPLAY',b'XDG_RUNTIME_DIR',b'XDG_CONFIG_HOME',b'HOME'):
            env[key.decode()] = value.decode()

def call(service, method, *args):
    path = '/org/cutefish/CrystalGlass' if service.endswith('CrystalGlass') else '/org/cutefish/WindowDebug1'
    reply = subprocess.check_output(['gdbus','call','--session','--dest',service,'--object-path',path,
        '--method',service+'.'+method,*map(str,args)],env=env,text=True)
    if reply.strip()=="(true,)": return True
    if reply.strip()=="(false,)": return False
    return ast.literal_eval(reply)[0]
def settings(method, *args): return call('org.cutefish.CrystalGlass',method,*args)
def debug(method, *args): return call('org.cutefish.WindowDebug1',method,*args)
def windows():
    return [w for w in json.loads(debug('ListWindows')) if w['appId']=='org.cutefish.CrystalGlass.Settings']
def wait(predicate, message):
    for _ in range(60):
        value = predicate()
        if value: return value
        time.sleep(.1)
    raise AssertionError(message)
def update(value): assert settings('UpdateSettings',json.dumps(value)) is True
def click(x,y):
    assert debug('PointerMotion',float(x),float(y))
    time.sleep(.15)
    assert debug('PointerButton',272,'true')
    time.sleep(.08)
    assert debug('PointerButton',272,'false')

original = json.loads(settings('GetSettings'))
assert 'backgroundOnly' in original and 'chromiumIntegration' not in original
log = tempfile.TemporaryFile(mode='w+')
app = subprocess.Popen(['cutefish-crystal-glass-settings'],env=env,stdout=log,stderr=log)
try:
    window = wait(lambda: windows() and windows()[0], 'Settings application did not map')
    time.sleep(.6)
    update({'enabled':True,'transparency':37,'blur':63,'excludedApplications':[]})
    config = Path(env.get('XDG_CONFIG_HOME', str(Path(env['HOME'])/'.config')))/'cutefish/crystal-glass.json'
    assert json.loads(config.read_text())['transparency']==37
    wait(lambda: any(abs(s['alpha']-.63)<.01 for s in windows()[0]['surfaces']), 'Existing window opacity did not update')
    update({'excludedApplications':['org.cutefish.CrystalGlass.Settings']})
    wait(lambda: all(s['alpha']==1 for s in windows()[0]['surfaces']), 'Application exclusion did not update')
    update(original)
    time.sleep(.3)
    Path('/tmp/crystal-fork-settings.png').write_bytes(urllib.request.urlopen(
        'http://127.0.0.1:8082/api/screenshot?display=primary',timeout=10).read())
    # WindowHeader: 22px controls, 4px inset. x=40 hits minimize in either theme.
    x,y,_,_ = windows()[0]['contentBounds']
    click(x+40,y+15)
    wait(lambda: windows()[0]['state']=='minimized', 'Header minimize button did not work')
    assert app.poll() is None
    assert debug('RestoreWindow',window['id'])
    time.sleep(.5)
    x,y,_,_ = windows()[0]['contentBounds']
    click(x+15,y+15)
    wait(lambda: app.poll() is not None, 'Header close button did not work')
    assert app.returncode==0
    print('PASS: native settings UI, live opacity/exclusion, persistence, minimize and close header buttons')
except Exception:
    log.seek(0); print(log.read()[-4000:])
    raise
finally:
    update(original)
    if app.poll() is None:
        app.terminate()
        app.wait(timeout=5)
    log.close()
