#!/usr/bin/env python3
"""Extract the pinned genuine Big Sur EndpointSecurity provider for a lab candidate."""
from pathlib import Path
import importlib.util,mmap,json,subprocess,struct,plistlib,hashlib
r=Path(__file__).resolve().parents[2];a=r/'arm64';out=a/'build/endpointsecurity-01'
out.mkdir(exist_ok=True)
spec=importlib.util.spec_from_file_location('provider',a/'tools/build-native-apfs.py')
p=importlib.util.module_from_spec(spec);spec.loader.exec_module(p)
ident='com.apple.iokit.EndpointSecurity'
host=a/'build/recovery-apfs-01/arm-recovery-apfs-82/kernel-recovery-apfs.candidate'
p.DEFAULT_HOST=host
host_symbols={t[-1] for t in (l.split() for l in subprocess.check_output(['llvm-nm',host],text=True).splitlines()) if len(t)>=3 and t[1].lower()!='u'}
overrides={
 '__ZN24AppleMobileFileIntegrity22AMFIEntitlementGetBoolEP4procPKcPb':'_rvn_es_entitlement_bool',
 '_responsibility_get_responsible_proc':'_rvn_es_responsible_proc',
 '_mac_policy_register':'_rvn_es_mac_policy_register',
 '_sysctl_register_oid':'_rvn_es_sysctl_register',
 '_kernel_thread_start':'_rvn_es_kernel_thread_start',
 '_thread_call_allocate':'_rvn_es_thread_call_allocate',
}
with p.BOOTKC.open('rb') as f,mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ) as image:
 k=p.KernelCollection(f,image);m=k.member(ident);regions=k.segments(m);syms=k.symbols(m)
 lines,report=p.build_apfs_object(k,host_symbols,module_ident=ident,prefix='_rvn_es',
    extra_providers=('com.apple.driver.AppleMobileFileIntegrity','com.apple.security.quarantine'),import_overrides=overrides)
 # Assert that all cross-section ADR and external B/BL instructions are covered.
 text,_,offset,size=regions['__TEXT_EXEC'];counts={'external_direct_branches':0,'cross_section_adr':0}
 for i,(word,) in enumerate(struct.iter_unpack('<I',image[offset:offset+size])):
  pc=text+4*i
  if word&0x7c000000==0x14000000:
   target=pc+p.signed(word&0x3ffffff,26)*4
   if not text<=target<text+size:counts['external_direct_branches']+=1
  elif word&0x9f000000==0x10000000:
   target=pc+p.signed(((word>>5)&0x7ffff)<<2|((word>>29)&3),21)
   if not text<=target<text+size:counts['cross_section_adr']+=1
 assert not any(counts.values()),counts
 # Add stable aliases for the actual configuration and 335-slot callback table.
 fixes={reg[0]+fx.offset:fx for reg in [regions['__DATA'],regions['__DATA_CONST']] for fx in k.fixups(reg)}
 conf=syms['__ZL10mac_policy'];ops=fixes[conf+32].target
 def loc(addr):
  names=[n for n,v in syms.items() if v==addr]
  if names:
   name=sorted(names)[0]
   if name=='_kmod_info':return '_rvn_es_kmod_info'
   if name=='__start':return '_rvn_es_start'
   if name in p.CLASHING_SYMBOLS or name in host_symbols:
    return '_rvn_es_local_'+name.lstrip('_')
   return name
  return f'_rvn_es_{addr-regions["__TEXT"][0]:x}'
 lines+=['.globl _rvn_es_policy_conf','.set _rvn_es_policy_conf, __ZL10mac_policy',
         '.globl _rvn_es_policy_ops',f'.set _rvn_es_policy_ops, {loc(ops)}']
 # Native sysctl descriptors are translated by the existing checked adapter.
 sysctls=[]
 for name,address in syms.items():
  if not name.startswith('_sysctl__') or name.endswith('_children'):continue
  reg=regions['__DATA'];raw=image[reg[2]+address-reg[0]:reg[2]+address-reg[0]+80]
  number,kind=struct.unpack_from('<iI',raw,16);assert number==-1
  assert struct.unpack_from('<ii',raw,72)==(1,0)
  parent=fixes[address];handler=fixes.get(address+48)
  def target(addr):
   row=report['external_targets'].get(addr)
   return row['symbol'] if row else loc(addr)
  sysctls.append({'name':name,'source':name,'parent':target(parent.target),
                  'handler':target(handler.target) if handler else '0','kind':kind})
 lines+=['.section __DATA_CONST,__rvn_es_oids,regular','.p2align 3',
         '.globl _rvn_es_sysctls_begin,_rvn_es_sysctls_end','_rvn_es_sysctls_begin:']
 for row in sysctls:
  lines += [f'.quad {row["source"]}, {row["parent"]}, {row["handler"]}',
            f'.long {row["kind"]},0']
 lines+=['_rvn_es_sysctls_end:']
 # Retain a checked raw callback manifest for versioned registration.
 hooks=[]
 for i in range(335):
  fx=fixes.get(ops+8*i)
  if fx:
   assert fx.authenticated and fx.key==0 and not fx.address_diversity
   hooks.append((i,loc(fx.target)))
 assert len(hooks)==63
 lines+=['.section __DATA_CONST,__rvn_es_hooks,regular','.p2align 3',
         '.globl _rvn_es_hooks_begin,_rvn_es_hooks_end','_rvn_es_hooks_begin:']
 for i,target in hooks:lines += [f'.quad {target}',f'.long {i},0']
 lines+=['_rvn_es_hooks_end:']
 info_region=k.ranges['__PRELINK_INFO'];raw=image[info_region[2]:info_region[2]+info_region[3]]
 d=plistlib.loads(raw[:raw.index(b'</plist>')+8])
 info=next(x for x in d['_PrelinkInfoDictionary'] if x['CFBundleIdentifier']==ident)
 (out/'Info.plist').write_bytes(plistlib.dumps(info))
 report.update(donor_sha256=k.digest,branch_audit=counts,sysctls=sysctls,policy_hooks=len(hooks),
               policy_conf=hex(conf),policy_ops=hex(ops),host=str(host))
source=out/'endpointsecurity-kernel.S';source.write_text('\n'.join(lines)+'\n')
obj=out/'endpointsecurity-kernel.o'
subprocess.run(['clang','-target','aarch64-apple-darwin19.6','-c',source,'-o',obj],check=True)
ctors=[n for n in syms if n.startswith('__GLOBAL__sub_I')]
assert len(ctors)==3
asm=['.text','.p2align 2','.globl _ravyn_es_call_constructors','_ravyn_es_call_constructors:',
     'stp x29,x30,[sp,#-16]!','mov x29,sp']
asm += ['bl '+n for n in ctors]
asm += ['ldp x29,x30,[sp],#16','ret']
(out/'constructors.S').write_text('\n'.join(asm)+'\n')
subprocess.run(['clang','-target','aarch64-apple-darwin19.6','-c',out/'constructors.S','-o',out/'constructors.o'],check=True)
report['object_sha256']=hashlib.sha256(obj.read_bytes()).hexdigest()
(out/'endpointsecurity-object.json').write_text(json.dumps(report,indent=2)+'\n')
print('Built genuine ES provider, 63 hooks; unresolved adapters:',report['missing_from_host'])
