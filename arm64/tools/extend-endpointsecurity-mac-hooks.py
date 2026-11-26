#!/usr/bin/env python3
"""Backport the four populated Big Sur ES MAC hooks using Apple's reference."""
from pathlib import Path
import re,shutil
r=Path(__file__).resolve().parents[2];x=r/'src/ravynos/Kernel/xnu'
ref=r/'src/apple-xnu-8020.140.41-reference'
backup=r/'arm64/build/endpointsecurity-01/source-before'
def edit(rel,change):
 p=x/rel;s=p.read_text();out=change(s)
 assert out!=s,rel
 dst=backup/rel
 if dst.exists():raise SystemExit(f'Backup exists: {dst}')
 dst.parent.mkdir(parents=True,exist_ok=True);shutil.copy2(p,dst);p.write_text(out)
def replace(s,old,new):
 assert s.count(old)==1,(old,s.count(old))
 return s.replace(old,new,1)
hooks={42:'file_notify_close',123:'proc_notify_cs_invalidated',137:'vnode_notify_reclaim',172:'proc_check_remote_thread_create'}
reference=(r/'arm64/build/recovery-authd-81/mac-policy-big-sur-reference.h').read_text()
def header(s):
 definitions=[]
 for i,n in hooks.items():
  ty='mpo_'+n+'_t'
  definition=re.search(r'typedef\s+\w+\s+'+ty+r'\s*\(.*?\);',reference,re.S)
  assert definition,n
  definitions.append(definition.group())
  s=replace(s,f'uintptr_t unsupported_slot_{i}; /* {i}: mpo_{n} */',f'{ty} *mpo_{n}; /* {i}: mpo_{n} */')
  s=s.replace(f'__builtin_offsetof(struct mac_policy_ops_v80, unsupported_slot_{i})',f'__builtin_offsetof(struct mac_policy_ops_v80, mpo_{n})')
  s=replace(s,f'\tif (modern->unsupported_slot_{i} != 0) return ENOTSUP;',f'\t/* Slot {i} uses the modern-only dispatcher. */')
 marker='struct mac_policy_ops_v80 {'
 return replace(s,marker,'\n\n'.join(definitions)+'\n\n'+marker)
edit('security/mac_policy_v80.h',header)
def framework(s):
 marker='int     mac_file_check_change_offset'
 at=s.index(marker)
 decl='''/* Big Sur EndpointSecurity notification/remote-thread callbacks. */
void mac_file_notify_close(kauth_cred_t, struct fileglob *);
void mac_proc_notify_cs_invalidated(proc_t);
void mac_vnode_notify_reclaim(struct vnode *);
int mac_proc_check_remote_thread_create(struct task *, int, thread_state_t,
    mach_msg_type_number_t);

'''
 return s[:at]+decl+s[at:]
edit('security/mac_framework.h',framework)
def add_function(s,source,name,dispatch):
 pattern=r'(?:void|int)\n'+name+r'\(.*?\n\}\n'
 m=re.search(pattern,source,re.S);assert m,name
 body=m.group().replace('MAC_PERFORM(', 'MAC_PERFORM_V80(').replace('MAC_CHECK(', 'MAC_CHECK_V80(')
 # The modern macro passes one parenthesized argument tuple.
 if dispatch=='file':body=body.replace('file_notify_close, cred, fg, NULL, ((fg->fg_flag & FWASWRITTEN) ? 1 : 0)', 'file_notify_close, (cred, fg, NULL, ((fg->fg_flag & FWASWRITTEN) ? 1 : 0))')
 elif dispatch=='proc':body=body.replace('proc_notify_cs_invalidated, proc','proc_notify_cs_invalidated, (proc)')
 elif dispatch=='vnode':body=body.replace('vnode_notify_reclaim, vp','vnode_notify_reclaim, (vp)')
 else:body=body.replace('proc_check_remote_thread_create, cred, proc, flavor, new_state, new_state_count','proc_check_remote_thread_create, (cred, proc, flavor, new_state, new_state_count)')
 return s+'\n/* Backported from Apple XNU 8020.140.41; v75/v80 signatures match. */\n'+body
edit('security/mac_file.c',lambda s:add_function(s,(ref/'security/mac_file.c').read_text(),'mac_file_notify_close','file'))
edit('security/mac_vfs.c',lambda s:add_function(s,(ref/'security/mac_vfs.c').read_text(),'mac_vnode_notify_reclaim','vnode'))
def process(s):
 s=add_function(s,(ref/'security/mac_process.c').read_text(),'mac_proc_notify_cs_invalidated','proc')
 return add_function(s,(ref/'security/mac_process.c').read_text(),'mac_proc_check_remote_thread_create','check')
edit('security/mac_process.c',process)
def descriptor(s):
 old='\tfp->f_flags |= FP_CLOSING;\n'
 new=old+'''
#if CONFIG_MACF
    if (fp->f_type == DTYPE_VNODE) {
        kauth_cred_t close_cred;
        proc_fdunlock(p);
        close_cred = kauth_cred_proc_ref(p);
        mac_file_notify_close(close_cred, fp->f_fglob);
        kauth_cred_unref(&close_cred);
        proc_fdlock(p);
    }
#endif
'''
 s=replace(s,old,new)
 old='\treturn (*fp->f_ops->fo_write)(fp, uio, flags, ctx);'
 new='''    user_ssize_t original = uio_resid(uio);
    int error = (*fp->f_ops->fo_write)(fp, uio, flags, ctx);
    if (uio_resid(uio) < original)
        __atomic_fetch_or(&fp->f_fglob->fg_flag, FWASWRITTEN, __ATOMIC_RELAXED);
    return error;'''
 return replace(s,old,new)
edit('bsd/kern/kern_descrip.c',descriptor)
def subr(s):
 old='\tif (active && (flags & DOCLOSE)) {'
 new='''#if CONFIG_MACF
    if (vp->v_mount != NULL)
        mac_vnode_notify_reclaim(vp);
#endif

'''+old
 return replace(s,old,new)
edit('bsd/vfs/vfs_subr.c',subr)
def cs(s):
 old='\t\t\tcs_procs_invalidated++;\n\t\t\tverbose = 1;'
 new=old+'''
#if CONFIG_MACF
            mac_proc_notify_cs_invalidated(p);
#endif'''
 return replace(s,old,new)
edit('bsd/kern/kern_cs.c',cs)
def threads(s):
 s=replace(s,'extern void proc_exit(void *);',
  '#if CONFIG_MACF\n/* Mach-side declaration: avoid pulling BSD kauth types into this unit. */\nextern int mac_proc_check_remote_thread_create(task_t, int, thread_state_t,\n    mach_msg_type_number_t);\n#endif\nextern void proc_exit(void *);')
 for name,args in [('thread_create_internal2','-1, NULL, 0'),('thread_create_running_internal2','flavor, new_state, new_state_count')]:
  start=s.index('\n'+name+'(');point=s.index('\n\tresult = thread_create_internal(',start)
  text='''
#if CONFIG_MACF
    if (from_user && current_task() != task &&
        mac_proc_check_remote_thread_create(task, '''+args+''') != 0)
        return KERN_DENIED;
#endif
'''
  s=s[:point]+text+s[point:]
 return s
edit('osfmk/kern/thread.c',threads)
print('Backported four real MAC operations; source backups:',backup)
