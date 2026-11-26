#!/usr/bin/env python3
"""Inventory genuine Big Sur EndpointSecurity imports against the current kernel."""
import sys,mmap,json,subprocess,collections
from pathlib import Path
a=Path(__file__).resolve().parents[1];r=a.parent
sys.path.insert(0,str(a/'build/recovery-native-sandbox-82'))
from bootkc import KernelCollection
ident='com.apple.iokit.EndpointSecurity'
host=a/'build/recovery-apfs-01/arm-recovery-apfs-82/kernel-recovery-apfs.candidate'
defined=set()
for l in subprocess.check_output(['llvm-nm',host],text=True).splitlines():
 t=l.split()
 if len(t)==3 and t[1].upper()!='U':defined.add(t[2])
p=a/'build/bigsur-kc-20g165/kernelcache.release.mac13g.macho'
with p.open('rb') as f,mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ) as data:
 k=KernelCollection(f,data);m=k.member(ident);segments=k.segments(m)
 providers=[];names=collections.defaultdict(set)
 for owner in k.entries:
  member=k.member(owner)
  for name,reg in k.segments(member).items():
   if not name.startswith('__LINK'):providers.append((reg[0],reg[0]+reg[1],owner))
  for n,v in k.symbols(member).items():names[v].add(n)
 def owner(address):
  return next((o for lo,hi,o in providers if lo<=address<hi),None)
 targets=collections.defaultdict(list)
 for seg in ['__DATA_CONST','__DATA']:
  for fix in k.fixups(segments[seg]):
   if owner(fix.target)!=ident:
    targets[fix.target].append({'segment':seg,'offset':fix.offset,'auth':fix.authenticated})
 rows=[]
 for target,refs in targets.items():
  ns=sorted(names[target]);present=sorted(set(ns)&defined)
  rows.append({'address':hex(target),'provider':owner(target),'aliases':ns,
               'present':present,'references':refs})
 missing=[row for row in rows if not row['present']]
 report={'bundle':ident,'donor_sha256':k.digest,'host':str(host),'imports':len(rows),
         'present':len(rows)-len(missing),'missing':len(missing),
         'providers':dict(collections.Counter(row['provider'] for row in rows)),
         'missing_symbols':[row['aliases'] for row in missing],'targets':rows}
out=a/'logs/endpointsecurity-import-inventory-01.json';out.write_text(json.dumps(report,indent=2)+'\n')
print(json.dumps({x:report[x] for x in report if x!='targets'},indent=2))
