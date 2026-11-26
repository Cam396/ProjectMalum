#!/usr/bin/env python3
"""Build a snapshot-only ARM64 UART controlling-terminal helper."""
from pathlib import Path
import subprocess,os,gzip,base64,json
r=Path(__file__).resolve().parents[2];d=r/'arm64/build/installed-console-session';d.mkdir(exist_ok=True)
syms=['dyld_stub_binder','_fork','_waitpid','_setsid','_open','_ioctl','_tcsetpgrp','_getpgrp','_dup2','_execl','_printf','__exit']
(d/'System.tbd').write_text("--- !tapi-tbd-v3\narchs: [ arm64 ]\nplatform: macosx\ninstall-name: '/usr/lib/libSystem.B.dylib'\nexports:\n - archs: [ arm64 ]\n   symbols: [ "+', '.join(syms)+" ]\n...\n")
cmds=[['clang','-target','arm64-apple-macos11','-O2','-Wall','-Wextra','-Werror','-ffreestanding','-fno-stack-protector','-c',str(r/'arm64/tools/installed-console-session.c'),'-o',str(d/'session.o')],
[str(r/'build/Toolchains/Default.xctoolchain/usr/bin/ld64'),'-arch','arm64','-macos_version_min','11.0','-e','_main','-adhoc_codesign','-o',str(d/'session'),str(d/'session.o'),str(d/'System.tbd')]]
env=os.environ.copy();env['LD_LIBRARY_PATH']=str(r/'build/host/lib')+':'+str(r/'build/Toolchains/Default.xctoolchain/usr/lib')
for c in cmds:subprocess.run(c,env=env,check=True)
(d/'session.gz.b64').write_text(base64.b64encode(gzip.compress((d/'session').read_bytes(),mtime=0)).decode())
(d/'build.json').write_text(json.dumps({'commands':cmds,'scope':'Snapshot-only controlling terminal helper; no entitlements or service emulation'},indent=2)+'\n')
print('UART transfer bytes',len((d/'session.gz.b64').read_text()))
