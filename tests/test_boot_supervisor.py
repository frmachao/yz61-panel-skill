"""Exercise the boot supervisor without the panel, including fail-open recovery."""
import os
import signal
import subprocess
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

def wait_for(condition, timeout=8):
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        if condition(): return
        time.sleep(.04)
    raise AssertionError('condition timed out')


def run(case):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        text = (ROOT / 'native/boot-supervisor.sh').read_text()
        text = text.replace('RUNTIME=/tmp/panel-client', 'RUNTIME="$FIXTURE"').replace('/dev/input/event0','/dev/null').replace('sleep 90 &','sleep 1 &')
        supervisor = root / 'supervisor.sh'
        supervisor.write_text(text)
        scripts = {
            'pidof': 'echo "$QT_PID"',
            'dd': 'exit 0',
            'panel-client': '''if [ -f "$FIXTURE/once" ]; then
    [ "$1" = --managed ] || exit 78
else
    [ "$1" = --boot-menu ] || exit 78
fi
touch "$FIXTURE/touch-grabbed"
while [ ! -f "$FIXTURE/touch-start" ]; do sleep .03; done
if [ "$CASE" = temporary ] && [ ! -f "$FIXTURE/once" ]; then touch "$FIXTURE/once"; exit 42; fi
if [ "$CASE" = guardian ]; then echo $$ > "$FIXTURE/child"; sleep 40; fi
if [ "$CASE" = crash ]; then exit 7; fi
exit 0''',
        }
        for name, script in scripts.items():
            p = root / name
            p.write_text('#!/bin/sh\n' + script + '\n')
            p.chmod(0o755)
        qt = subprocess.Popen(['sleep','60'])
        env = dict(os.environ, FIXTURE=tmp, QT_PID=str(qt.pid), CASE=case, PATH=f'{tmp}:{os.environ["PATH"]}')
        proc = subprocess.Popen(['sh',str(supervisor),str(root/'panel-client')],env=env,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,start_new_session=True)
        def resumed():
            state=subprocess.check_output(['ps','-o','state=','-p',str(qt.pid)],text=True).strip()
            return not state.startswith('T')
        try:
            if case == 'guardian':
                wait_for(lambda: (root/'child').exists())
                assert not resumed()
                proc.kill(); proc.wait(timeout=2)
                wait_for(resumed, timeout=7)
                wait_for(lambda: not (root/'managed.lock').exists())
            else:
                code=proc.wait(timeout=15)
                assert code == (7 if case=='crash' else 0), (case,code)
                assert resumed()
                assert not (root/'managed.lock').exists()
                if case=='temporary': assert (root/'once').exists()
        finally:
            try: os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError: pass
            os.kill(qt.pid,signal.SIGCONT)
            qt.terminate(); qt.wait(timeout=3)

if __name__ == '__main__':
    for case in ('exit', 'temporary', 'crash', 'guardian'): run(case)
    print('Boot supervisor verified (normal exit, temporary stock, crash, supervisor killed).')
