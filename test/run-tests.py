# Runs the stand-in tests (build\Release\HeadCamTest.exe) side by side, each scene in a folder of its own with its own
# ini, and prints one OK / FAIL line per scene (the failed scenes' checks under them).
#
#   python test\run-tests.py              the scenes that what changed since the last full pass can affect
#   python test\run-tests.py all          every scene: before installing a build for a game test or releasing
#   python test\run-tests.py <area|scene> ...   those (areas: see AREAS)
#   python test\run-tests.py --list       the areas and their scenes, and what changed since the last full pass
#   -v                                    every scene's checks, not only the failed ones'
#
# "What changed": the sources are compared with their copies from the last run of every scene that passed
# (build\test-baseline). A file is mapped to areas by FILE_AREAS; main.cpp line by line: by AREA_WORDS (a changed
# line naming an area's things), else by the function it is in (FUNCTION_AREAS), else every area. Comment-only lines
# need no test. The basic camera scene (SMOKE) always runs with the rest.
#
# Each scene's output goes to <folder>\<scene>.txt, its log stays in <folder>\<scene>\TrueFirstPersonCamera.log (the
# folder: %TEMP%\tfpc-tests). Scenes and what they check: see test\testhost.cpp.
import concurrent.futures
import difflib
import os
import re
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HOST = os.path.join(ROOT, 'build', 'Release', 'HeadCamTest.exe')
ASI = os.path.join(ROOT, 'build', 'Release', 'TrueFirstPersonCamera.asi')
BASELINE = os.path.join(ROOT, 'build', 'test-baseline')
OUT = os.path.join(os.environ.get('TEMP', '.'), 'tfpc-tests')
INI_VERSION = 14  # main.cpp kIniVersion: an older number would make the plugin rewrite the ini

# What every scene starts from (keys left out take the plugin's defaults)
BASE = {
    'StartOn': '1', 'ToggleKey': 'F3', 'Forward': '0.10', 'ForwardSlow': '0.10', 'ForwardRide': '0.29',
    'ForwardSwim': '0.10', 'UpSwim': '0.25', 'StepSmooth': '0', 'NoFade': '1', 'DialogueFirstPerson': '0',
    'AimGameCamera': '1', 'AimBack': '1.0', 'AimShift': '0', 'AimHold': '1', 'AimSmooth': '0.7', 'AimZoom': '0',
    'AimDistance': '20', 'ArrowSide': '0.25', 'ArrowUp': '0.1', 'FovScale': '1.45', 'UseBodyHead': '0',
    'PreferBones': '0', 'NoSceneryFade': '1',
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
    'arrownative': (24, {}, {}),  # the arrow by the game's camera target: a far aiming camera after it
    'arrownozoom': (24, {}, {}),  # the arrow by the game's camera target: no predator zoom before it
    'print': (18, dict(BODY, StepSmooth='0.10'), {}),
    'freeze': (18, dict(BODY, StepSmooth='0.10'), {}),
    'stale': (18, dict(BODY, StepSmooth='0.10'), {}),
    'step': (14, dict(BODY, StepSmooth='0.10'), {}),
    'aimclear': (24, dict(BODY, StepSmooth='0.10'), {}),
    'ride': (18, dict(BODY, ForwardRide='0.40'), {}),
    'swim': (23, dict(BODY, ForwardSwim='0.20', UpSwim='0.08'), {}),
    'talk': (25, dict(BODY, DialogueFirstPerson='1', DialogueMouseLook='1', DialogueLookKey='RButton'), {}),
    'talkgame': (25, dict(BODY, DialogueFirstPerson='0', DialogueMouseLook='1', DialogueLookKey='RButton'), {}),
    'talkcut': (25, dict(BODY, DialogueFirstPerson='1', DialogueMouseLook='1', DialogueLookKey='RButton'), {}),
    'pick': (28, BODY, {'PickAfter': '8', 'PickPresses': '2'}),
    'nolist': (12, dict(BODY, PreferBones='0'), {}),  # (the stand-in's skeleton for the search is not the 12-bone kind)
    'fade': (17, {}, {}),  # NoSceneryFade: the game's PassParams constant buffer (a real DirectX 11 device)
    'sneak': (14, BODY, {}),  # SteadyTurns: the body turns 90 degrees under a still view
    'sneakoff': (14, dict(BODY, SteadyTurns='0'), {}),
    'hang': (16, BODY, {}),  # SteadyTurns: hanging (the game's states 0x04 off, 0x0A on): the camera follows the head
    'airstep': (14, BODY, {}),
    'crouchload': (14, BODY, {}),
    'takedown': (14, BODY, {}),   # a takedown: steady turns lets go (the game's states 0x05 off, 0x15 on)
    'flip': (14, dict(BODY, FollowHeadInFalls='1'), {}),  # a high fall (0x31 / 0x32): the view follows the flip, not the take-off or the landing roll
    'flipoff': (14, BODY, {}),    # the same, the setting as it comes (off): never followed
    'jumphead': (14, dict(BODY, FollowHeadInFalls='1'), {}),  # a plain jump (0x03 0x0F): the view never follows the head
    'fastsail': (14, BODY, {}),   # the big ship's fast sailing (the game's Trireme Travel camera, 27 m out): first person kept
    'fastsailoff': (14, dict(BODY, FastSailFirstPerson='0'), {}),  # the same, setting off: the game's camera
    'lookdown': (14, BODY, {}),   # looking down at the body: steady turns eases off  # the game's camera still beside the body: the view axis is the game's (+Y), not learnt  # SteadyTurns: 0.6 s in the air (0x04 off, 0x0F on), the head low: kept; not swimming
    'head': (20, {}, {}),  # HideHead: records taken in first person, given back at once (menus, a rebuilt proxy)
}

# What each part of the mod is tested by
AREAS = {
    'camera': ['print', 'freeze', 'stale', 'step', 'nolist', 'pick'],  # the head spot: skeletons, bones, steps
    'aiming': ['aim', 'aimgame', 'zoom', 'hold', 'fov', 'arrow', 'airkill', 'arrownative', 'arrownozoom', 'aimclear'],
    'riding': ['ride', 'swim'],                  # the forward offsets by speed, swimming and diving
    'dialogue': ['talk', 'talkgame', 'talkcut'],
    'fade': ['fade'],                            # NoSceneryFade
    'turns': ['sneak', 'sneakoff', 'hang', 'airstep', 'crouchload', 'takedown', 'lookdown', 'flip', 'flipoff', 'jumphead',
              'fastsail', 'fastsailoff'],  # SteadyTurns, the view axis, the experiments
    'head': ['head'],                            # HideHead
}
SMOKE = ['print']
# Files that only one part of the mod uses (any other changed file: every area, except main.cpp: below)
FILE_AREAS = {
    'src/headhide.cpp': ['head'], 'src/headhide.h': ['head'], 'src/headassets.h': ['head'],
    'src/nearfade.cpp': ['fade'], 'src/nearfade.h': ['fade'],
    'src/bones.cpp': ['camera'], 'src/bones.h': ['camera'],
    'src/gamestates.cpp': ['dialogue', 'turns', 'riding'], 'src/gamestates.h': ['dialogue', 'turns', 'riding'],
    'src/dialoguelight.cpp': ['dialogue'], 'src/dialoguelight.h': ['dialogue'],
    'src/camtarget.cpp': ['aiming'], 'src/camtarget.h': ['aiming'],
}
# main.cpp: a changed line naming one of these is that area's (case ignored)
AREA_WORDS = {
    'head': r'headhide|headFrame|HideHead|kFpGrace',
    'turns': r'steady',
    'aiming': r'aim|arrow|zoom|handBack|handedBack|notArrow|fovBase',
    'riding': r'rid(e|ing)|swim|gallop|forwardSlow|forwardRide',
    'dialogue': r'talk|dialog|lookKey|lookHold',
    'fade': r'nearfade|SceneryFade',
}
# main.cpp: functions whose changes touch only these areas (a function not here: every area)
FUNCTION_AREAS = {
    'ArrowView': ['aiming'],
    'LearnHead': ['camera'],
}
SOURCES = ['CMakeLists.txt', 'test/testhost.cpp']  # + everything in src/ and kit/src/


def source_files():
    files = list(SOURCES)
    for top in ('src', os.path.join('kit', 'src')):
        for d, _, names in os.walk(os.path.join(ROOT, top)):
            files += [os.path.relpath(os.path.join(d, n), ROOT).replace('\\', '/') for n in names
                      if n.endswith(('.cpp', '.h', '.cmake', '.txt'))]
    return sorted(set(files))


def read_lines(path):
    try:
        with open(path, encoding='utf-8', errors='replace') as f:
            return f.read().splitlines()
    except OSError:
        return None


def functions(lines):
    """Line index -> the name of the top-level function it is in (None outside one)."""
    owner, name, depth = [None] * len(lines), None, 0
    for i, l in enumerate(lines):
        if name is None:
            m = re.match(r'^[A-Za-z_][\w:<>,\s\*&]*?\b(\w+)\s*\([^;]*\)\s*(const\s*)?\{\s*(//.*)?$', l)
            if m and not l.startswith(('namespace', 'struct', 'class', 'enum')):
                name = m.group(1)
        if name is not None:
            owner[i] = name
            if l == '}':
                name = None
    return owner


def changed_areas():
    """(areas, reasons) for what changed since the last full pass; areas None = every scene."""
    if not os.path.isdir(BASELINE):
        return None, ['no full pass yet (build\\test-baseline missing)']
    areas, reasons = set(), []
    for rel in source_files():
        now, was = read_lines(os.path.join(ROOT, rel)), read_lines(os.path.join(BASELINE, rel))
        if now == was:
            continue
        if was is None or now is None:
            return None, ['%s is %s' % (rel, 'new' if was is None else 'gone')]
        if rel in FILE_AREAS:
            areas.update(FILE_AREAS[rel])
            reasons.append('%s -> %s' % (rel, ', '.join(FILE_AREAS[rel])))
            continue
        if rel != 'src/main.cpp':
            return None, ['%s changed (used by everything)' % rel]
        owner = functions(now)
        for op, a1, a2, b1, b2 in difflib.SequenceMatcher(None, was, now, autojunk=False).get_opcodes():
            if op == 'equal':
                continue
            at = min(b1, len(now) - 1)  # (lines taken out: where they were)
            fn = owner[at] if now else None
            for text in was[a1:a2] + now[b1:b2]:  # the lines taken out and the lines put in
                text = text.strip()
                if not text or text.startswith('//'):
                    continue
                hit = [a for a, w in AREA_WORDS.items() if re.search(w, text, re.I)]
                if not hit and fn in FUNCTION_AREAS:
                    hit = FUNCTION_AREAS[fn]
                if not hit:
                    return None, ['main.cpp near line %d (%s) changed: %s' % (at + 1, fn or 'outside a function', text[:80])]
                areas.update(hit)
                reasons.append('main.cpp near line %d (%s) -> %s' % (at + 1, fn or 'outside a function', ', '.join(hit)))
    return areas, list(dict.fromkeys(reasons))


def save_baseline():
    shutil.rmtree(BASELINE, ignore_errors=True)
    for rel in source_files():
        dst = os.path.join(BASELINE, rel)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy(os.path.join(ROOT, rel), dst)


def write_ini(path, headcam, test):
    lines = ['[HeadCam]', 'IniVersion=%d' % INI_VERSION] + ['%s=%s' % kv for kv in headcam.items()]
    if test:
        lines += ['', '[Test]'] + ['%s=%s' % kv for kv in test.items()]
    with open(path, 'w', encoding='utf-16') as f:  # (UTF-16 with BOM, like the plugin's own)
        f.write('\r\n'.join(lines) + '\r\n')


def run(scene):
    seconds, changes, test = SCENES[scene]
    folder = os.path.join(OUT, scene)
    shutil.rmtree(folder, ignore_errors=True)
    os.makedirs(folder)
    shutil.copy(ASI, folder)
    write_ini(os.path.join(folder, 'TrueFirstPersonCamera.ini'), dict(BASE, **changes), test)
    try:
        p = subprocess.run([HOST, folder, str(seconds), scene], capture_output=True, text=True, timeout=seconds + 30)
        out, code = p.stdout, p.returncode
    except subprocess.TimeoutExpired as e:
        out, code = (e.stdout or b'').decode(errors='replace') + '\n(timed out)\n', -1
    with open(os.path.join(OUT, scene + '.txt'), 'w', encoding='utf-8') as f:
        f.write(out)
    checks = [l for l in out.splitlines() if l.endswith(('OK', 'FAIL')) and not l.startswith('t=')]
    if code != 0 and not checks:
        checks = out.strip().splitlines()[-3:]
    return scene, code, checks


def main():
    args = sys.argv[1:]
    verbose = '-v' in args
    args = [a for a in args if a != '-v']
    if args == ['--list']:
        for a, scenes in AREAS.items():
            print('%-9s %s' % (a, ' '.join(scenes)))
        areas, reasons = changed_areas()
        print('\nchanged since the last full pass: %s' % ('every area' if areas is None else ', '.join(sorted(areas)) or 'nothing'))
        for r in reasons:
            print('  ' + r)
        return 0
    if args == ['all']:
        scenes = list(SCENES)
    elif args:
        bad = [a for a in args if a not in SCENES and a not in AREAS]
        if bad:
            print('unknown: %s (areas: %s)' % (' '.join(bad), ' '.join(AREAS)))
            return 2
        scenes = []
        for a in args:
            scenes += AREAS.get(a, [a])
    else:
        areas, reasons = changed_areas()
        for r in reasons[:12]:
            print('  ' + r)
        if len(reasons) > 12:
            print('  ... and %d more' % (len(reasons) - 12))
        if areas is None:
            scenes = list(SCENES)
            print('-> every scene')
        elif not areas:
            print('nothing changed since the last full pass: no scenes to run (python test\\run-tests.py all runs them anyway)')
            return 0
        else:
            scenes = SMOKE + [s for a in sorted(areas) for s in AREAS[a]]
            print('-> areas %s' % ', '.join(sorted(areas)))
    scenes = list(dict.fromkeys(scenes))
    os.makedirs(OUT, exist_ok=True)
    t0 = time.time()
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(scenes)) as pool:
        results = list(pool.map(run, scenes))
    failed = 0
    for scene, code, checks in results:
        failed += code != 0
        print('%-9s %s' % (scene, 'OK' if code == 0 else 'FAIL (exit %d)' % code))
        if verbose or code != 0:
            for c in checks:
                print('          ' + c)
    print('%d of %d scenes passed in %.0f s (output in %s)' % (len(results) - failed, len(results), time.time() - t0, OUT))
    if not failed and len(results) == len(SCENES):
        save_baseline()
        print('every scene passed: this is the new "last full pass" (build\\test-baseline)')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
