#!/usr/bin/env python3
"""Temporary Linux-only shutdown check using real systemd with private devices/network."""
import os,re,sys,tempfile,shutil,subprocess as sp,time,uuid
from pathlib import Path
src=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else Path(__file__).resolve().parent/'../app'
launcher=(src/'vibepollo.sh').read_text()
assert not re.search(r'\b(pkill|killall|kill|sudo|reboot)\b',launcher)
assert Path('/proc/1/comm').read_text().strip()=='systemd'
service='vp-council4-'+uuid.uuid4().hex
def call(*args,timeout=15,**kwargs):
    return sp.run(args,capture_output=True,text=True,timeout=timeout,**kwargs)
with tempfile.TemporaryDirectory(prefix='vp-isolated-') as td:
    root=Path(td)
    a=root/'app';d=root/'data';h=root/'init';commands=root/'bin'
    for f in (a,a/'bin',d,h,commands):f.mkdir()
    # Same service invocation and process tree as the launcher's systemd unit.
    # Use a shell and sleep instead of ever linking to TV, audio or input APIs.
    shutil.copy('/bin/dash',a/'bin/vibepollo')
    shutil.copy('/bin/sleep',a/'bin/vpcap')
    (d/'sunshine.conf').write_text(f'{a}/bin/vpcap 150 &\necho $! > {d}/child\nwait\n')
    hook=h/'60-vibepollo'
    hook.write_text(f'# {a}/vibepollo.sh start\n')
    for cmd in ('pidof','flock','grep','mkdir','rm','cat','stat','sleep'):(commands/cmd).symlink_to(shutil.which(cmd))
    ctl=shutil.which('systemctl')
    # The wrapper can touch only the test unit. Inject one failing stop then pass through.
    wrapper=commands/'systemctl'
    wrapper.write_text(f'''#!/bin/sh
[ "$2" = "{service}" ] || exit 84
case "$1" in
  stop) [ ! -e "{root}/fail" ] || exit 3 ;;
  show) ;;
  *) exit 83 ;;
esac
exec {ctl} "$@"
''')
    wrapper.chmod(0o755)
    env={'PATH':str(commands),'VP_APP':str(a),'VP_DATA':str(d),'VP_INITD':str(h),'VP_LS2':str(root/'ls2'),'VP_UNIT':service}
    unrelated=sp.Popen([a/'bin/vpcap','150'])
    try:
        out=call('systemd-run','--unit='+service,'--collect','-p','PrivateNetwork=yes','-p','PrivateDevices=yes','-p','KillMode=control-group','-p','TimeoutStopSec=4','-p','LimitCORE=0','-p','WorkingDirectory='+str(a),a/'bin/vibepollo',d/'sunshine.conf')
        assert out.returncode==0,out.stderr[:200]
        until=time.monotonic()+5
        while not (d/'child').exists() and time.monotonic()<until:time.sleep(.02)
        child=int((d/'child').read_text())
        main=int(call(ctl,'show',service,'--property=MainPID','--value').stdout)
        assert child>1 and main>1 and Path(f'/proc/{child}/comm').read_text().strip()=='vpcap'
        assert Path(f'/proc/{unrelated.pid}/comm').read_text().strip()=='vpcap'
        (root/'fail').touch()
        for action in ('stop','remove'):
            res=call('/bin/dash',src/'vibepollo.sh',action,env=env)
            assert res.returncode!=0 and 'Stop failed.' in res.stdout,(res.stdout,res.stderr[:200],call(ctl,'show',service,'-p','ExecStart','-p','KillMode').stdout[:350])
            assert hook.exists() and unrelated.poll() is None
            assert all(Path(f'/proc/{pid}').exists() for pid in (main,child))
        (root/'fail').unlink()
        t=time.monotonic()
        res=call('/bin/dash',src/'vibepollo.sh','stop',env=env)
        assert res.returncode==0 and 'Host stopped.' in res.stdout,(res.stdout,res.stderr[:200])
        elapsed=time.monotonic()-t
        until=time.monotonic()+2
        while any(Path(f'/proc/{pid}').exists() for pid in (main,child)) and time.monotonic()<until:time.sleep(.025)
        assert hook.exists() and unrelated.poll() is None
        assert not any(Path(f'/proc/{pid}').exists() for pid in (main,child))
        print('Real systemd PASS. Failed stop and remove preserved both service processes and hook. Successful stop took %.3fs, zero owned children, unrelated vpcap survived.'%elapsed)
    finally:
        call(ctl,'stop',service)
        if unrelated.poll() is None:unrelated.terminate()
        unrelated.wait(timeout=3)
        assert call(ctl,'is-active',service).returncode!=0
