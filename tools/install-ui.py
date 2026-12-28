#!/usr/bin/env python3
"""Install early selection with a byte-identical factory launcher backup."""
import argparse
import hashlib
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

from device_common import ROOT, require_panel, require_panel_binary, require_panel_hardware, run_adb, shell

PERSIST = '/usr/data/panel-client'
INIT = '/etc/init.d/S70YZ61_UPDATE'
FACTORY = '/etc/init.d/.S70YZ61_UPDATE.original'
EARLY_INIT = '/etc/init.d/S21zpanel-choice'
LEGACY = '/etc/init.d/S71panel-client'
FACTORY_HASH = 'e575a5e3a4d58a3a12b2ebee7dc6c8a962b9b7352e4766e4cf6cdb852aba6a7e'
UIRUN_HASH = '72929608ee2651cae4c1293eb4d5883ec095affd7d8960fafac98f8b63395ebb'
PREVIOUS_WRAPPER_HASH = 'b0dfdf56210893ce9cbf6fe2015884ec27550e78f270877f40d73e5d0c984143'
BACKUP = ROOT / 'work/factory-launchers'
NETEASE_CONFIG = '{"mode":"direct","session_file":"/usr/data/panel-client/netease-session.json"}\n'


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def remote_digest(path):
    return shell(f'sha256sum {path}').split()[0]


def exists(path):
    return shell(f'test -f {path} && echo yes || echo no') == 'yes'


def push_verified(local, remote, mode='755'):
    run_adb('push', str(local), remote + '.new')
    if remote_digest(remote + '.new') != digest(local):
        raise RuntimeError(f'Checksum mismatch: {local.name}')
    shell(f'chmod {mode} {remote}.new && mv {remote}.new {remote} && sync')
    if remote_digest(remote) != digest(local):
        raise RuntimeError(f'Installed checksum mismatch: {local.name}')


def verify_backup():
    for name, expected in [('S70YZ61_UPDATE', FACTORY_HASH), ('uirun.sh', UIRUN_HASH)]:
        path = BACKUP / name
        if not path.is_file() or digest(path) != expected:
            raise RuntimeError('Run backup and verify the original launcher files before installing')


def take_backup():
    source = FACTORY if exists(FACTORY) else INIT
    BACKUP.parent.mkdir(mode=0o700, exist_ok=True)
    if not BACKUP.exists():
        with TemporaryDirectory(dir=BACKUP.parent) as temp:
            staged = Path(temp) / 'factory-launchers'
            staged.mkdir(mode=0o700)
            for remote, name, expected in [(source, 'S70YZ61_UPDATE', FACTORY_HASH),
                                           ('/usr/bin/uirun.sh', 'uirun.sh', UIRUN_HASH)]:
                local = staged / name
                run_adb('pull', remote, str(local))
                if digest(local) != expected:
                    raise RuntimeError(f'Unexpected factory launcher: {name}')
            staged.rename(BACKUP)
    verify_backup()
    print('Factory launcher backup verified: work/factory-launchers/')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=['check', 'backup', 'install', 'disable', 'status'])
    parser.add_argument('--with-netease', action='store_true', help='Install the optional direct music service')
    args = parser.parse_args()
    if args.with_netease and args.action != 'install':
        parser.error('--with-netease only applies to install')
    require_panel()
    if args.action == 'status':
        print(shell(f'if test -f {PERSIST}/enabled; then echo ENABLED; else echo DISABLED; fi; '
                    f'sha256sum {INIT} {FACTORY} {EARLY_INIT} /usr/bin/uirun.sh 2>/dev/null || true; '
                    'pidof panel-client YZ61_UPDATE || true'))
        return

    # Refuse to overwrite unknown init entries, irrespective of backup presence.
    current_init_hash = remote_digest(INIT)
    if current_init_hash not in {FACTORY_HASH, PREVIOUS_WRAPPER_HASH, digest(ROOT / 'native/S70panel-choice')}:
        raise RuntimeError('Unexpected S70 launcher; refusing boot changes')
    early_exists = exists(EARLY_INIT)
    legacy_exists = exists(LEGACY)
    if early_exists and remote_digest(EARLY_INIT) != digest(ROOT / 'native/S21zpanel-choice'):
        raise RuntimeError('Unexpected S21 entry; refusing boot changes')
    if legacy_exists and remote_digest(LEGACY) != digest(ROOT / 'native/S71panel-client'):
        raise RuntimeError('Unexpected S71 entry; refusing boot changes')
    if remote_digest('/usr/bin/uirun.sh') != UIRUN_HASH:
        raise RuntimeError('Factory UI launcher changed; refusing boot changes')
    if args.action == 'check':
        require_panel_hardware()
        if exists(FACTORY):
            if remote_digest(FACTORY) != FACTORY_HASH:
                raise RuntimeError('Factory backup checksum mismatch')
        elif current_init_hash != FACTORY_HASH:
            raise RuntimeError('Factory backup missing; refusing boot changes')
        print('Verified software fingerprint and launchers. Confirm matching board hardware and GPIO wiring before deploying; the product label alone is not decisive.')
        return
    if args.action == 'backup':
        take_backup()
        return
    if args.action == 'install':
        require_panel_hardware()
        verify_backup()
        required = [ROOT / '.tools/build/bluetooth-agent', ROOT / '.tools/build/native/panel-client']
        if args.with_netease:
            required.append(ROOT / '.tools/build/netease-client')
        if not all(path.is_file() for path in required):
            raise RuntimeError('Build the selected panel components before installing')
        for path in required:
            require_panel_binary(path)

    # Preserve the sole known-good factory launcher outside rcS's S??* glob.
    if not exists(FACTORY):
        if current_init_hash != FACTORY_HASH:
            raise RuntimeError('Factory backup missing; refusing boot changes')
        if args.action == 'install':
            shell(f'cp {INIT} {FACTORY}.new && chmod 755 {FACTORY}.new && mv {FACTORY}.new {FACTORY} && sync')
    if exists(FACTORY) and remote_digest(FACTORY) != FACTORY_HASH:
        raise RuntimeError('Factory backup checksum mismatch')

    if args.action == 'disable':
        # Disable before removing anything else, so interruption remains fail-open.
        shell(f'rm -f {PERSIST}/enabled && sync')
        shell(f'mkdir -p /tmp/panel-client; touch /tmp/panel-client/early-stop; '
              f'if test -x {PERSIST}/early-supervisor.sh; then {PERSIST}/early-supervisor.sh stop || true; fi; '
              'if test -f /tmp/panel-client/early.pid; then '
              'p=$(cat /tmp/panel-client/early.pid); case "$p" in (""|*[!0-9]*|0|1) ;; (*) kill -TERM "$p" 2>/dev/null || true;; esac; fi; '
              f'if test -f {FACTORY}; then '
              f'cp {FACTORY} {INIT}.restore && chmod 755 {INIT}.restore && mv {INIT}.restore {INIT}; fi; '
              f'rm -f {EARLY_INIT}; '
              f'if test -f {LEGACY}; then {LEGACY} stop; rm -f {LEGACY}; fi; sync')
        if remote_digest(INIT) != FACTORY_HASH or exists(EARLY_INIT) or exists(f'{PERSIST}/enabled'):
            raise RuntimeError('Factory restore verification failed')
        # Restore the current screen too, but never start Qt over a live chooser.
        shell('for i in 1 2 3; do pidof panel-client >/dev/null 2>&1 || break; sleep 1; done; '
              'if pidof panel-client >/dev/null 2>&1; then exit 1; fi; '
              f'if ! pidof YZ61_UPDATE >/dev/null 2>&1 && ! pidof uirun.sh >/dev/null 2>&1; then {INIT} start; fi')
        print('Disabled new UI; original launcher restored and early entry removed.')
        return

    agent = ROOT / '.tools/build/bluetooth-agent'
    panel = ROOT / '.tools/build/native/panel-client'
    shell(f'mkdir -p {PERSIST} && chmod 700 {PERSIST} && rm -f {PERSIST}/enabled && sync')
    push_verified(agent, PERSIST + '/bluetooth-agent')
    push_verified(panel, PERSIST + '/panel-client')
    push_verified(ROOT / 'native/early-supervisor.sh', PERSIST + '/early-supervisor.sh')
    if args.with_netease:
        push_verified(ROOT / '.tools/build/netease-client', PERSIST + '/netease-client')
        if not exists(PERSIST + '/netease.json'):
            with TemporaryDirectory() as temp:
                config = Path(temp) / 'netease.json'
                config.write_text(NETEASE_CONFIG, encoding='utf-8')
                push_verified(config, PERSIST + '/netease.json', '600')
    if legacy_exists:
        shell(f'rm {LEGACY} && sync')
    push_verified(ROOT / 'native/S21zpanel-choice', EARLY_INIT)
    push_verified(ROOT / 'native/S70panel-choice', INIT)
    if remote_digest(FACTORY) != FACTORY_HASH or remote_digest('/usr/bin/uirun.sh') != UIRUN_HASH:
        raise RuntimeError('Factory scripts changed; refusing to enable')
    if remote_digest(EARLY_INIT) != digest(ROOT / 'native/S21zpanel-choice') or remote_digest(INIT) != digest(ROOT / 'native/S70panel-choice'):
        raise RuntimeError('Selector init checksum mismatch; refusing to enable')
    shell(f'touch {PERSIST}/enabled && sync')
    print('Early selector enabled; factory script preserved and verified. Reboot to apply.')


if __name__ == '__main__':
    try:
        main()
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        raise SystemExit(f'Panel operation stopped: {error}') from None
