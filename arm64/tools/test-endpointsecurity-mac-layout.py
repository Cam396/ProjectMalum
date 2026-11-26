#!/usr/bin/env python3
"""Host ABI checks of real four ES hook fields; not kernel enforcement coverage."""
from pathlib import Path
import json,re,subprocess
r=Path(__file__).resolve().parents[2];d=r/'arm64/build/endpointsecurity-layout-test';d.mkdir(exist_ok=True)
stub=d/'include/security';stub.mkdir(parents=True,exist_ok=True)
legacy=(r/'src/ravynos/Kernel/xnu/security/mac_policy.h').read_text()
body=legacy.split('struct mac_policy_ops {',1)[1].split('};',1)[0]
fields=re.findall(r'(mpo_\w+_t)\s*\*\s*(mpo_\w+)\s*;',body)
assert len(fields)>300
base='''#include <sys/types.h>
#include <stdint.h>
#include <stddef.h>
typedef int mac_policy_handle_t; struct mac_policy_conf;
typedef int cpu_type_t; typedef void *kauth_cred_t; typedef void *socket_t;
typedef uint64_t user_addr_t; typedef void *io_object_t;
struct fileglob; struct mount; struct label; struct vnode; struct attrlist;
struct proc; struct componentname; struct thread;
'''+''.join('typedef int '+t+'(void);\n' for t in sorted(set(t for t,n in fields)))
base+='struct mac_policy_ops {\n'+''.join(t+' *'+n+';\n' for t,n in fields)+'};\n'
(stub/'mac_policy.h').write_text('typedef unsigned *thread_state_t; typedef unsigned mach_msg_type_number_t;\n'+base)
source=d/'test.c'
source.write_text(r'''
#define _DEFAULT_SOURCE 1
#include <assert.h>
#include <stdio.h>
#include <strings.h>
#include <security/mac_policy_v80.h>
static unsigned seen;
static void closed(kauth_cred_t c,struct fileglob *f,struct label*l,int modified){
 assert(c==(void*)1&&f==(void*)2&&l==0&&modified==1);seen|=1;
}
static void invalid(struct proc*p){assert(p==(void*)3);seen|=2;}
static void reclaim(struct vnode*v){assert(v==(void*)4);seen|=4;}
static int remote(kauth_cred_t c,struct proc*p,int flavor,thread_state_t st,mach_msg_type_number_t n){
 assert(c==(void*)1&&p==(void*)3&&flavor==-1&&st==0&&n==0);seen|=8;return EPERM;
}
int main(void){
 struct mac_policy_ops_v80 m={0};struct mac_policy_ops l;
 assert(sizeof(m)==335*8);
 assert(offsetof(struct mac_policy_ops_v80,mpo_file_notify_close)==42*8);
 assert(offsetof(struct mac_policy_ops_v80,mpo_proc_notify_cs_invalidated)==123*8);
 assert(offsetof(struct mac_policy_ops_v80,mpo_vnode_notify_reclaim)==137*8);
 assert(offsetof(struct mac_policy_ops_v80,mpo_proc_check_remote_thread_create)==172*8);
 m.mpo_file_notify_close=closed;m.mpo_proc_notify_cs_invalidated=invalid;
 m.mpo_vnode_notify_reclaim=reclaim;m.mpo_proc_check_remote_thread_create=remote;
 memset(&l,0xa5,sizeof(l));assert(mac_policy_translate_v80(&m,&l)==0);
 unsigned char zero[sizeof(l)]={0};assert(memcmp(&l,zero,sizeof(l))==0);
 m.mpo_file_notify_close((void*)1,(void*)2,0,1);
 m.mpo_proc_notify_cs_invalidated((void*)3);m.mpo_vnode_notify_reclaim((void*)4);
 assert(m.mpo_proc_check_remote_thread_create((void*)1,(void*)3,-1,0,0)==EPERM);
 assert(seen==15);
 memset(&l,0xa5,sizeof(l));unsigned char before[sizeof(l)];memcpy(before,&l,sizeof(l));
 m.unsupported_slot_2=1;assert(mac_policy_translate_v80(&m,&l)==ENOTSUP);
 assert(memcmp(before,&l,sizeof(l))==0);
 puts("ES_MAC_LAYOUT: accepted typed hooks; arguments and denial preserved; unknown hook rejected atomically");
}
''')
cmd=['cc','-std=c11','-O2','-Wall','-Wextra','-Werror','-fsanitize=undefined','-I'+str(d/'include'),'-I'+str(r/'src/ravynos/Kernel/xnu'),str(source),'-o',str(d/'test')]
subprocess.run(cmd,check=True);p=subprocess.run([str(d/'test')],check=True,capture_output=True,text=True)
report={'scope':__doc__,'stdout':p.stdout,'exit_code':p.returncode,'command':cmd}
(r/'arm64/logs/endpointsecurity-mac-layout-tests.json').write_text(json.dumps(report,indent=2)+'\n')
print(p.stdout,end='')
