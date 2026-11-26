#!/usr/bin/env python3
"""Capture a bounded, read-only thread/stack snapshot of a paused lab guest.
Offsets match the DEVELOPMENT_ARM64_BCM2837 dSYM; verify them when changing
the XNU build configuration. QEMU is resumed even when inspection fails.
"""
import argparse,bisect,json,re,socket,struct,subprocess
from pathlib import Path
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--name',required=True);p.add_argument('--kernel',required=True,type=Path)
p.add_argument('--output',required=True,type=Path);a=p.parse_args()
assert re.fullmatch('[A-Za-z0-9_-]+',a.name)
root=Path(__file__).resolve().parents[2];logs=root/'arm64/logs'
assert a.output.resolve().is_relative_to(logs) and not a.output.exists()
syms={}
for l in subprocess.check_output(['llvm-nm','-n',a.kernel],text=True).splitlines():
 t=l.split()
 if len(t)==3 and re.fullmatch('[a-fA-F0-9]+',t[0]):syms[t[2]]=int(t[0],16)
pairs=sorted((v,k) for k,v in syms.items());addresses=[v for v,k in pairs]
def symbol(v):
 i=bisect.bisect_right(addresses,v)-1
 return (pairs[i][1]+'+'+hex(v-pairs[i][0])) if i>=0 else hex(v)
s=socket.socket(socket.AF_UNIX);s.settimeout(10);s.connect(str(logs/(a.name+'.qmp.sock')))
f=s.makefile('rwb',buffering=0);f.readline()
def q(c,args=None):
 f.write(json.dumps({'execute':c,**({'arguments':args} if args else {})}).encode()+b'\n')
 while True:
  r=json.loads(f.readline())
  if 'error' in r:raise RuntimeError(r)
  if 'return' in r:return r['return']
def read(address,n):
 text=q('human-monitor-command',{'command-line':f'x /{n}gx {address:#x}'})
 values=re.findall(r'0x([a-fA-F0-9]+)',text)
 if len(values)!=n:raise RuntimeError(text)
 return [int(v,16) for v in values]
def ptr(x):return x>=0xffffffe000000000
def stack(fp):
 out=[];seen=set()
 for _ in range(32):
  if not ptr(fp) or fp in seen or fp&7:break
  seen.add(fp)
  try:nxt,lr=read(fp,2)
  except RuntimeError:break
  out.append({'fp':hex(fp),'lr':hex(lr),'symbol':symbol(lr)})
  if not ptr(nxt) or nxt<=fp or nxt-fp>0x4000:break
  fp=nxt
 return out
q('qmp_capabilities');q('stop');threads=[]
try:
 head=syms['_threads'];node=read(head,1)[0];seen=set()
 for _ in range(256):
  if node==head or node in seen or not ptr(node):break
  seen.add(node);t=node
  nxt=read(t+0x308,1)[0]
  wait=read(t+0x20,1)[0];cont=read(t+0x88,1)[0];ks=read(t+0x98,1)[0];task=read(t+0x328,1)[0]
  ksp=read(t+0x4a0,1)[0]
  proc=read(task+0x3e0,1)[0] if ptr(task) else 0
  row={'thread':hex(t),'wait':hex(wait),'wait_symbol':symbol(wait),'continuation':symbol(cont) if cont else None,'kstack':hex(ks),'ksp':hex(ksp)}
  if ptr(proc):
   row['pid']=read(proc+0x68,1)[0]&0xffffffff
   row['name']=struct.pack('<QQQQ',*read(proc+0x2a8,4)).split(b'\0')[0].decode(errors='replace')
  upcb=read(t+0x480,1)[0]
  if ptr(upcb):
   row['user_state']=hex(upcb)
   row['user_fp'],row['user_lr'],row['user_sp'],row['user_pc']=[hex(v) for v in read(upcb+0xf0,4)]
  if ptr(ksp) and ks:
   fp,lr=read(ksp+0xf0,2)
   row['saved_lr']=symbol(lr);row['stack']=stack(fp)
  threads.append(row);node=nxt
finally:q('cont');s.close()
a.output.write_text(json.dumps({'name':a.name,'kernel':str(a.kernel),'threads':threads},indent=2)+'\n')
for r in threads:
 print(r.get('pid','-'),r.get('name','kernel'),r['thread'],'wait',r['wait'],r['wait_symbol'],'cont',r['continuation'])
 if r.get('stack'):print('  '+' <- '.join(x['symbol'] for x in r['stack'][:18]))
