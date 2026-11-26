#!/usr/bin/env python3
"""Temporary root UART shell in a snapshot-only installed-system boot.
Start at the single-user prompt. This retains the UART connection across exit,
preventing the later diagnostic shell from receiving backend EOF.
Queue bounded single-line commands as *.txt in the printed inbox directory.
"""
import argparse,base64,json,plistlib,re,socket,time
from pathlib import Path
p=argparse.ArgumentParser(description=__doc__);p.add_argument('--name',required=True);p.add_argument('--seconds',type=int,default=600);a=p.parse_args()
assert re.fullmatch('[a-zA-Z0-9_-]+',a.name) and 0<a.seconds<=1800
root=Path(__file__).resolve().parents[2];logs=root/'arm64/logs'
live=json.loads((logs/(a.name+'-live.json')).read_text())
assert any('snapshot=on' in x for x in live['command']), 'Diagnostic shell requires disposable QEMU snapshot mode'
inbox=logs/(a.name+'-console-inbox');inbox.mkdir(exist_ok=False)
print('Console command inbox:',inbox,flush=True)
s=socket.socket(socket.AF_UNIX);s.settimeout(.1);s.connect(live['uart'])
output=(logs/(a.name+'-console-diagnostic.txt')).open('xb',buffering=0)
def collect(until=None,seconds=1):
 deadline=time.monotonic()+seconds;data=bytearray()
 while time.monotonic()<deadline:
  try:
   chunk=s.recv(65536)
   if not chunk:raise EOFError('Guest UART closed')
   output.write(chunk);data.extend(chunk)
  except socket.timeout:pass
  if until and until.encode() in bytes(data).replace(b'\r',b''):return
 if until:raise TimeoutError(until)
def send(line,mark=None):
 assert line.endswith('\n') and line.count('\n')==1 and '\r' not in line and len(line.encode())<=320
 for i in range(0,len(line),48):s.sendall(line[i:i+48].encode());time.sleep(.01)
 collect('\n'+mark+'\n' if mark else None,15 if mark else 1)
try:
 payload=plistlib.dumps(dict(Label='org.ravyn.bootdiagnostic',ProgramArguments=['/private/var/tmp/rvn-console-session'],RunAtLoad=True,StandardInputPath='/dev/console',StandardOutPath='/dev/console',StandardErrorPath='/dev/console'))
 enc=base64.b64encode(payload).decode()
 commands=['/sbin/mount -uw /System/Volumes/Data; mkdir -p /System/Volumes/Data/Library/LaunchDaemons; : > /System/Volumes/Data/private/var/tmp/rvn-diag.b64']
 commands += ["printf %s '"+enc[i:i+120]+"' >> /System/Volumes/Data/private/var/tmp/rvn-diag.b64" for i in range(0,len(enc),120)]
 session=(root/'arm64/build/installed-console-session/session.gz.b64').read_text()
 commands += [': > /System/Volumes/Data/private/var/tmp/rvn-session.b64']
 commands += ["printf %s '"+session[i:i+120]+"' >> /System/Volumes/Data/private/var/tmp/rvn-session.b64" for i in range(0,len(session),120)]
 commands += ['/usr/bin/base64 -D < /System/Volumes/Data/private/var/tmp/rvn-session.b64 | /usr/bin/gzip -d > /System/Volumes/Data/private/var/tmp/rvn-console-session; chmod 755 /System/Volumes/Data/private/var/tmp/rvn-console-session']
 commands += ['/usr/bin/base64 -D < /System/Volumes/Data/private/var/tmp/rvn-diag.b64 > /System/Volumes/Data/Library/LaunchDaemons/org.ravyn.bootdiagnostic.plist',
              'chmod 644 /System/Volumes/Data/Library/LaunchDaemons/org.ravyn.bootdiagnostic.plist']
 for i,c in enumerate(commands):
  mark='RVN_DIAG_'+str(i);send(c+'; echo '+mark+'\n',mark)
 send('exit\n')
 print('Resumed normal launchd boot; UART remains connected.',flush=True)
 deadline=time.monotonic()+a.seconds
 while time.monotonic()<deadline:
  for cmd in sorted(inbox.glob('*.txt')):
   send(cmd.read_text());cmd.rename(cmd.with_suffix('.sent'))
   print('Sent',cmd.name,flush=True)
  collect(seconds=.3)
finally:
 s.close();output.close()
