# Runs the stand-in tests (build\Release\HeadCamTest.exe) side by side, each scene in a folder of its own with its own
# ini, and prints one OK / FAIL line per scene.
#
#   python test\run-tests.py [folder for the runs] [scene ...]
#
# The folder defaults to %TEMP%\tfpc-tests. Each scene's output goes to <folder>\<scene>.txt; its log stays in
# <folder>\<scene>\TrueFirstPersonCamera.log. Scenes and what they check: see test\testhost.cpp.
import concurrent.futures
import os
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HOST = os.path.join(ROOT, 'build', 'Release', 'HeadCamTest.exe')
ASI = os.path.join(ROOT, 'build', 'Release', 'TrueFirstPersonCamera.asi')
INI_VERSION = 10  # main.cpp kIniVersion: an older number would make the plugin rewrite the ini

# What every scene starts from (keys left out take the plugin's defaults)
BASE = {
    'StartOn': '1', 'ToggleKey': 'F3', 'Forward': '0.10', 'ForwardSlow': '0.10', 'ForwardRide': '0.29',
    'ForwardSwim': '0.10', 'UpSwim': '0.25', 'StepSmooth': '0', 'NoFade': '1', 'DialogueFirstPerson': '0',
    'AimGameCamera': '1', 'AimBack': '1.0', 'AimShift': '0', 'AimHold': '1', 'AimSmooth': '0.7', 'AimZoom': '0',
    'AimDistance': '20', 'ArrowSide': '0.25', 'ArrowUp': '0.1', 'FovScale': '1.45', 'UseBodyHead': '0',
    'PreferBones': '0',
}
# The full-body skeleton's head (the game's bone list)
BODY = {'UseBodyHead': '1', 'PreferBones': '12'}

# scene: (seconds, [HeadCam] changes, [Test] keys)
SCENES = {
    'aim': (24, {'AimShift': '1', 'AimGameCamera': '0'}, {}),
    'aimgame': (24, {}, {}),
    'zoom': (24, {'AimZoom': '0.5', 'FovScale': '1.0'}, {}),
    'hold': (24, {}, {}),
    'fov': (24, {'AimZoom': '1'}, {'GameFovScale100': '100'}),
    'arrow': (24, {}, {}),
    'airkill': (24, {}, {}),
    'print': (18, dict(BODY, StepSmooth='0.10'), {}),
    'freeze': (18, dict(BODY, StepSmooth='0.10'), {}),
    'stale': (18, dict(BODY, StepSmooth='0.10'), {}),
    'step': (14, dict(BODY, StepSmooth='0.10'), {}),
    'aimclear': (24, dict(BODY, StepSmooth='0.10'), {}),
    'ride': (18, dict(BODY, ForwardRide='0.40'), {}),
    'swim': (23, dict(BODY, ForwardSwim='0.20', UpSwim='0.08'), {}),
    'talk': (25, dict(BODY, DialogueFirstPerson='1', DialogueMouseLook='1', DialogueLookKey='RButton'), {}),
    'talkgame': (25, dict(BODY, DialogueFirstPerson='0', DialogueMouseLook='1', DialogueLookKey='RButton'), {}),
    'pick': (28, BODY, {'PickAfter': '8', 'PickPresses': '2'}),
    'nolist': (12, dict(BODY, PreferBones='0'), {}),  # (the stand-in's skeleton for the search is not the 12-bone kind)
}


def write_ini(path, headcam, test):
    lines = ['[HeadCam]', 'IniVersion=%d' % INI_VERSION] + ['%s=%s' % kv for kv in headcam.items()]
    if test:
        lines += ['', '[Test]'] + ['%s=%s' % kv for kv in test.items()]
    with open(path, 'w', encoding='utf-16') as f:  # (UTF-16 with BOM, like the plugin's own)
        f.write('\r\n'.join(lines) + '\r\n')


def run(scene, out_dir):
    seconds, changes, test = SCENES[scene]
    folder = os.path.join(out_dir, scene)
    shutil.rmtree(folder, ignore_errors=True)
    os.makedirs(folder)
    shutil.copy(ASI, folder)
    write_ini(os.path.join(folder, 'TrueFirstPersonCamera.ini'), dict(BASE, **changes), test)
    try:
        p = subprocess.run([HOST, folder, str(seconds), scene], capture_output=True, text=True, timeout=seconds + 30)
        out, code = p.stdout, p.returncode
    except subprocess.TimeoutExpired as e:
        out, code = (e.stdout or b'').decode(errors='replace') + '\n(timed out)\n', -1
    with open(os.path.join(out_dir, scene + '.txt'), 'w', encoding='utf-8') as f:
        f.write(out)
    checks = [l for l in out.splitlines() if l.endswith(('OK', 'FAIL')) and not l.startswith('t=')]
    return scene, code, checks


def main():
    args = sys.argv[1:]
    out_dir = args.pop(0) if args and args[0] not in SCENES else os.path.join(os.environ.get('TEMP', '.'), 'tfpc-tests')
    scenes = args or list(SCENES)
    os.makedirs(out_dir, exist_ok=True)
    t0 = time.time()
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(scenes)) as pool:
        results = list(pool.map(lambda s: run(s, out_dir), scenes))
    failed = 0
    for scene, code, checks in results:
        failed += code != 0
        print('%-9s %s' % (scene, 'OK' if code == 0 else 'FAIL (exit %d)' % code))
        for c in checks:
            print('          ' + c)
    print('%d of %d scenes passed in %.0f s (output in %s)' % (len(results) - failed, len(results), time.time() - t0, out_dir))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
