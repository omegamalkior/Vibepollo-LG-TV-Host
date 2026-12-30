#!/usr/bin/env python3
"""Exercise the real webOS launcher in private PID + network namespaces. No TV needed."""
from pathlib import Path
import os, sys, tempfile, shutil, subprocess as sp, hashlib, fcntl, re

HERE=Path(__file__).resolve().parent
app=Path(sys.argv[1]).resolve() if len(sys.argv)>1 else HERE/'../app'
assert set(os.listdir('/sys/class/net'))=={'lo'} or set(x.split(':')[0].strip() for x in Path('/proc/net/dev').read_text().splitlines()[2:])=={'lo'}
assert os.getpid() == 1, 'run with unshare -npf --mount-proc, not on the host'
source=(app/'vibepollo.sh').read_text()
assert not re.search(r'\b(pkill|killall|kill|sudo|reboot)\b',source)
assert 'KillMode=control-group' in source
def file(p,s,mode=0o755):
    p.write_text(s);p.chmod(mode)

with tempfile.TemporaryDirectory(prefix='vp-tests-') as td:
    r=Path(td)
    a,d,l,h,x=[r/y for y in ('app','data','ls2','init','commands')]
    for v in (a,d,l,h,x,a/'bin',a/'lib'):v.mkdir()
    file(a/'vibepollo.sh',source)
    file(a/'bin/vpcap','#!/bin/sh\nexit 90\n')
    file(a/'lib/ld-linux-aarch64.so.1','')
    shutil.copyfile(sys.executable,a/'bin/vibepollo')
    (a/'bin/vibepollo').chmod(0o755)
    # Explicit command allowlist. There is no device, real service manager or kill utility.
    for s in 'ls chmod cat awk grep mkdir rmdir rm mktemp mv stat flock'.split():
        (x/s).symlink_to(shutil.which(s))
    file(x/'pidof','#!/bin/sh\n[ "$STALE_PID" = 1 ]\n')
    file(x/'sleep','#!/bin/sh\n:\n')
    file(x/'ls-control','#!/bin/sh\necho scan >> "$LOG"\n[ "$SCENARIO" != scan-fail ]\n')
    file(x/'systemd-run','''#!/bin/sh
echo "launch $*" >> "$LOG"
[ "$SCENARIO" != launch-fail ] || exit 5
echo active > "$STATE"
''')
    file(x/'systemctl',r'''#!/bin/sh
echo "$*" >> "$LOG"
case "$1" in
  show)
    [ "$SCENARIO" != bus-down ] || exit 1
    state=$(cat "$STATE")
    if [ "$state" = inactive ]; then
       printf 'LoadState=not-found\nActiveState=inactive\nMainPID=0\n'; exit 4
    fi
    echo LoadState=loaded
    if [ "$SCENARIO" = crash ]; then echo ActiveState=activating; else echo ActiveState=$state; fi
    echo MainPID="$TEST_PID"
    if [ "$SCENARIO" = restart ]; then echo NRestarts=1; else echo NRestarts=0; fi
    if [ "$SCENARIO" = foreign ]; then path=/other/program; else path="$VP_APP/bin/vibepollo"; fi
    if [ "$SCENARIO" = wrong-mode ]; then echo KillMode=process; else echo KillMode=control-group; fi
    echo "ExecStart={ path=$path ; argv[]=$path $VP_DATA/sunshine.conf ; ignore_errors=no ; }"
    ;;
  stop)
    [ "$SCENARIO" != stop-fail ] || exit 1
    if [ "$SCENARIO" != still-running ]; then echo inactive > "$STATE"; fi
    ;;
  *) exit 70;;
esac
''')
    file(x/'curl',r'''#!/usr/bin/python3
import sys,http.client,os
if os.getenv('SCENARIO')=='curl-fail':sys.exit(7)
assert sys.argv[1:7]==['-q','--noproxy','*','-fsS','--max-time','1']
assert sys.argv[7]=='http://127.0.0.1:'+os.environ['TEST_PORT']+'/serverinfo'
c=http.client.HTTPConnection('127.0.0.1',int(os.environ['TEST_PORT']),timeout=1)
c.request('GET','/serverinfo')
res=c.getresponse()
assert res.status==200
print('not XML' if os.getenv('SCENARIO')=='bad-xml' else res.read().decode())
''')
    server=r/'loopback.py'
    file(server,'''import http.server,sys
class H(http.server.BaseHTTPRequestHandler):
 def log_message(self,*a):pass
 def do_GET(self):
  assert self.path=='/serverinfo'
  self.send_response(200)
  self.end_headers()
  self.wfile.write(b'<root status_code="200"><appversion>7</appversion></root>')
s=http.server.HTTPServer(('127.0.0.1',int(sys.argv[1]) if len(sys.argv)>1 else 0),H)
print(s.server_port,flush=True)
s.serve_forever()
''')
    proc=sp.Popen([a/'bin/vibepollo','-I','-B',server],stdout=sp.PIPE,text=True)
    bystander=sp.Popen(['/bin/sleep','120'],executable='/bin/sleep')
    try:
        port=int(proc.stdout.readline().strip())
        cfg=d/'sunshine.conf'
        hook=h/'60-vibepollo'
        log=r/'calls'
        state=r/'state'
        original='port = %d # custom port\nmouse = enabled\ncontroller = enabled\nkeyboard = disabled\nlog_path = test\n'%port
        cfg.write_text(original)
        (d/'state.json').write_text('existing pairing')
        (d/'credentials.json').write_text('existing credentials')
        (d/'apps.json').write_text('existing app list')
        def fingerprint():
            return [(v.name,hashlib.sha256(v.read_bytes()).hexdigest()) for v in sorted(d.glob('*.json'))]
        before=fingerprint()
        def old_hook():
            file(hook,'#!/bin/sh\n# original marker\n[ -x '+str(a)+'/vibepollo.sh ] && '+str(a)+'/vibepollo.sh start >/dev/null 2>&1 &\n')
            return hook.read_bytes()
        def reset():
            cfg.write_text(original)
            return old_hook()
        count=0
        def run(cmd,scenario='',running=True,good=True,match='',pid=None,stray=False):
            global count
            count+=1
            state.write_text('active' if running else 'inactive')
            log.write_text('')
            env={'PATH':str(x),'VP_APP':str(a),'VP_DATA':str(d),'VP_LS2':str(l),'VP_INITD':str(h),'VP_UNIT':'vp-council4-'+str(os.getpid()),
                 'SCENARIO':scenario,'STATE':str(state),'LOG':str(log),'TEST_PID':str(pid or proc.pid),'TEST_PORT':str(port),'STALE_PID':str(int(stray))}
            res=sp.run(['/bin/dash',a/'vibepollo.sh',cmd],env=env,stdout=sp.PIPE,stderr=sp.STDOUT,timeout=10,text=True)
            msg=res.stdout.strip()
            calls=log.read_text()
            assert (res.returncode==0)==good and match.lower() in msg.lower(),(cmd,scenario,res.returncode,msg,calls[:500])
            assert proc.poll() is None and bystander.poll() is None and before==fingerprint()
            return calls
        prev=reset()
        for cmd in ('stop','remove'):
            for sc,match in [('stop-fail','stop failed'),('still-running','still be running'),('bus-down','cannot check'),('foreign','ownership'),('wrong-mode','ownership')]:
                calls=run(cmd,sc,good=False,match=match)
                assert hook.read_bytes()==prev and cfg.read_text()==original and 'scan' not in calls
                if sc in ('foreign','wrong-mode','bus-down'):assert 'stop ' not in calls
            run(cmd,running=False,good=False,match='still be running',stray=True)
            assert hook.read_bytes()==prev
        run('stop',match='host stopped')
        assert hook.read_bytes()==prev
        assert 'stop ' not in run('stop',running=False,match='host stopped')
        assert 'launch' not in run('start',pid=bystander.pid,good=False,match='older host')
        assert 'stop ' not in run('start',pid=bystander.pid,good=False)
        assert hook.read_bytes()==prev
        run('status',pid=bystander.pid,match='older')
        run('status',match='running and ready')
        run('status',running=False,match='stopped')
        for scenario in ('crash','restart','bad-xml','curl-fail','launch-fail','scan-fail','bus-down'):
            for prior in (True,False):
                prev=reset()
                if not prior:hook.unlink()
                calls=run('start',scenario,running=False,good=False)
                assert (hook.read_bytes()==prev if prior else not hook.exists()),scenario
                assert cfg.read_text()==original
                if scenario in ('crash','restart','bad-xml','curl-fail'):assert 'stop ' in calls
        prev=reset()
        cfg.write_text('port=not-a-port\n')
        assert 'stop ' not in run('start',good=False,match='readiness')
        assert hook.read_bytes()==prev
        cfg.write_text('port=1\n')
        assert 'stop ' not in run('start',good=False,match='readiness')
        reset()
        assert 'launch' not in run('start',running=True,match='ready')
        assert 'original marker' not in hook.read_text() and os.access(hook,os.X_OK)
        hook.unlink()
        calls=run('start',running=False,match='ready')
        assert 'KillMode=control-group' in calls and 'TimeoutStopSec=4' in calls and hook.exists()
        assert cfg.read_text()==original
        registered={v:v.read_bytes() for v in l.rglob('*.json')}
        assert len(registered)==3
        run('remove','stop-fail',good=False,match='stop failed')
        assert all(v.read_bytes()==body for v,body in registered.items())
        assert hook.exists()
        run('remove',match='settings kept')
        assert not hook.exists() and not any(v.exists() for v in registered) and cfg.read_text()==original
        file(hook,'unrelated')
        assert 'stop ' not in run('remove',good=False,match='unrecognized')
        assert 'stop ' not in run('start',good=False,match='unrecognized')
        assert hook.read_text()=='unrelated'
        prev=reset()
        hwnd=os.open(d,os.O_RDONLY)
        try:
            fcntl.flock(hwnd,fcntl.LOCK_EX|fcntl.LOCK_NB)
            for action in ['start','stop','remove','viewonly','controls']:
                assert not run(action,good=False,match='already running')
            assert hook.read_bytes()==prev
        finally:os.close(hwnd)
        run('controls',good=False,match='stopped')
        run('viewonly',good=False,match='stopped')
        run('viewonly',running=False,match='disabled')
        assert 'mouse = disabled' in cfg.read_text() and 'controller = disabled' in cfg.read_text()
        assert 'log_path = test' in cfg.read_text()
        # A first installation defaults to 47989, unlike the earlier custom configuration.
        proc.terminate()
        proc.wait(timeout=4)
        proc=sp.Popen([a/'bin/vibepollo','-I','-B',server,'47989'],stdout=sp.PIPE,text=True)
        port=int(proc.stdout.readline().strip())
        assert port==47989
        cfg.unlink()
        run('start',running=False,match='ready')
        assert 'mouse = disabled' in cfg.read_text() and 'keyboard = disabled' in cfg.read_text()
        assert 'controller = disabled' in cfg.read_text()
        print('Launcher PASS',count,'isolated cases. Stop errors, ownership, pending states, stale build, startup readiness and registration checked.')
    finally:
        for p in (proc,bystander):
            if p.poll() is None:p.terminate()
            p.wait(timeout=5)
