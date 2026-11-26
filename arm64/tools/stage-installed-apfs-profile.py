#!/usr/bin/env python3
"""Stage a fresh installed-system profile without Recovery RAM disks."""
import argparse,json,re,subprocess
from pathlib import Path
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--name',required=True)
p.add_argument('--kernel',required=True,type=Path)
p.add_argument('--base-profile',type=Path,default=Path('arm64/images/arm-bigsur-installed-boot-21'))
p.add_argument('--single-user',action='store_true')
p.add_argument('--scratch-ramdisk',type=Path,help='Optional blank boot-time HFS scratch volume')
p.add_argument('--extension-manager-legacy',action='store_true',help='Opt in to the existing checked legacy kernelmanagerd adapter')
p.add_argument('--embedded-main-disk',action='store_true')
p.add_argument('--native-installed-policies',action='store_true')
p.add_argument('--no-irq-timeout',action='store_true')
a=p.parse_args()
root=Path(__file__).resolve().parents[2];images=root/'arm64/images'
assert re.fullmatch('[A-Za-z0-9][A-Za-z0-9_-]*',a.name)
dest=images/a.name
assert not dest.exists(),f'Profile exists: {dest}'
base=a.base_profile.resolve();kernel=a.kernel.resolve()
assert base.is_relative_to(images) and kernel.is_relative_to(root/'arm64/build')
m=json.loads((base/'inputs.json').read_text())
args=(base/'boot-args.bin').read_bytes()[108:716].split(b'\0')[0].decode()
words=args.split()
assert words[:6]==['-v','debug=0x14e','serial=3','kprintf=1','cpus=1','keepsyms=1']
skip=('ravyn_arm64e=','ravyn_user_fault=','bs_data_size=','rvn_main_disk=')
extra=[x for x in words[6:] if x!='-s' and not x.startswith(skip)]
if a.extension_manager_legacy:
 # Recovery-only client exceptions are irrelevant in an installed-system test.
 # Removing them also leaves room within the fixed ARM boot-argument buffer.
 extra=[x for x in extra if not x.startswith(('ravyn_recovery_agent_lookup=', 'ravyn_recovery_ui_lookup='))]
 extra.extend(['kernelmanagerd=1','kernelmanagerd_legacy=1'])
if a.embedded_main_disk:extra.append('rvn_main_disk=1')
if a.native_installed_policies:
 extra=[x for x in extra if not x.startswith(('rvn_kpac=', 'rvn_ip='))]
 extra.extend(['rvn_kpac=1','rvn_ip=1'])
if a.no_irq_timeout:extra.append('wdt=-1')
if a.single_user:extra.append('-s')
cmd=['python3',str(root/'arm64/tools/prepare-pi3-kernel.py'),'--name',a.name,
     '--board','pi5-core','--reference-cpu','neoverse-v1','--arm64e-reference',
     '--framebuffer','--recovery-disk','--emulated-pointer',
     '--platform-uuid',m['platform_uuid'],'--kernel',str(kernel),
     '--extra-boot-args',' '.join(extra)]
if a.scratch_ramdisk:
 cmd.extend(['--ramdisk',str(a.scratch_ramdisk.resolve(strict=True)),'--scratch-ramdisk'])
subprocess.run(cmd,check=True)
info_path=dest/'inputs.json';info=json.loads(info_path.read_text())
assert not info.get('aux_ramdisks')
assert ('ramdisk.img' in info['files']) == bool(a.scratch_ramdisk)
assert bool(info.get('scratch_ramdisk')) == bool(a.scratch_ramdisk)
info['os_environment']='installed_os'
info['installed_profile_base']=str(base)
info_path.write_text(json.dumps(info,indent=2)+'\n')
