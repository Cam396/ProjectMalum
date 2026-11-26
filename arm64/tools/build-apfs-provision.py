#!/usr/bin/env python3
"""Build a native APFS provisioning diagnostic and sign its declared lab right."""
import hashlib,json,os,plistlib,subprocess,tarfile
from pathlib import Path
r=Path(__file__).resolve().parents[2];b=r/'arm64/build/apfs-provision-01'
b.mkdir(exist_ok=True)
stub=b/'System.tbd'
stub.write_text("""--- !tapi-tbd-v3
archs: [ arm64e ]
platform: macosx
install-name: '/usr/lib/libSystem.B.dylib'
exports:
  - archs: [ arm64e ]
    symbols: [ dyld_stub_binder, _printf, _setbuf, ___stdoutp, _dlopen, _dlsym, _dlerror, _strtol, _strcmp ]
...
""")
tool=b/'apfs-provision';signed=b/'apfs-provision-entitled'
if signed.exists():raise SystemExit(f'Refusing to overwrite {signed}')
cmds=[
 ['/usr/bin/clang','-target','arm64e-apple-macos11','-O2','-Wall','-Wextra','-Werror',
  '-ffreestanding','-fno-stack-protector','-c',str(r/'arm64/tools/apfs-provision.c'),'-o',str(b/'tool.o')],
 [str(r/'build/Toolchains/Default.xctoolchain/usr/bin/ld64'),'-arch','arm64e',
  '-macos_version_min','11.0','-e','_main','-adhoc_codesign','-o',str(tool),str(b/'tool.o'),str(stub)]]
env=os.environ.copy()
env['LD_LIBRARY_PATH']=str(r/'build/host/lib')+':'+str(r/'build/Toolchains/Default.xctoolchain/usr/lib')
for cmd in cmds:subprocess.run(cmd,check=True,env=env)
rights={'com.apple.private.apfs.xart': True}
ent=b/'entitlements.plist';ent.write_bytes(plistlib.dumps(rights))
ipsw=r/'tools/vendor/ipsw-3.1.724/ipsw'
sign=[str(ipsw),'--no-color','macho','sign','--ad-hoc','--id','org.ravynos.lab.apfs-provision',
      '--ent',str(ent),'--output',str(signed),str(tool)]
subprocess.run(sign,check=True)
assert plistlib.loads(subprocess.check_output([str(ipsw),'--no-color','macho','info',str(signed),'--ent']))==rights
for source,name in [(tool,'payload.tar'),(signed,'payload-entitled.tar')]:
 with tarfile.open(b/name,'w',format=tarfile.USTAR_FORMAT) as t:
  t.add(source,arcname=source.name)
report={'commands':cmds+[sign],'entitlements':rights,'runtime_verified':False,
        'scope':'Explicitly selected disposable lab containers; no kernel entitlement override.',
        'files':{x.name:{'bytes':x.stat().st_size,'sha256':hashlib.sha256(x.read_bytes()).hexdigest()}
                 for x in [tool,signed,b/'payload.tar',b/'payload-entitled.tar']}}
(b/'build.json').write_text(json.dumps(report,indent=2)+'\n')
print(json.dumps(report,indent=2))
