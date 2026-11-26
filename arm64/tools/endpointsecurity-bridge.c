/* Typed v75/v80 policy and host process adapters for genuine Big Sur ES.
 * No dummy service, fabricated cache result, or unconditional entitlement.
 */
#include <sys/types.h>
#include <sys/systm.h>
#include <sys/proc_internal.h>
#include <sys/sysctl.h>
struct componentname;
struct sockaddr;
struct vnode_attr;
#include <security/mac_policy_v80.h>
#include "provider-callback-pac.h"
#include "native-sysctl-host-abi.h"

extern const struct native_pac_fixup rvn_es_fixups_begin[], rvn_es_fixups_end[];
extern unsigned char rvn_es_const_begin[],rvn_es_const_end[];
extern unsigned char rvn_es_data_begin[],rvn_es_data_end[];
extern unsigned char rvn_es_text_begin[],rvn_es_text_end[];
extern unsigned char rvn_es_ztv_begin[],rvn_es_ztv_end[];
extern uintptr_t rvn_es_policy_ops[335];
extern struct mac_policy_conf rvn_es_policy_conf;
struct es_hook { uintptr_t target; uint32_t slot,reserved; };
extern const struct es_hook rvn_es_hooks_begin[],rvn_es_hooks_end[];
extern const struct native_sysctl_binding rvn_es_sysctls_begin[],rvn_es_sysctls_end[];
static struct sysctl_oid sysctls[3];
static bool prepared;
static struct mac_policy_conf host_conf;
static union { uintptr_t slots[335]; struct mac_policy_ops_v80 typed; } host_ops;
_Static_assert(sizeof(struct mac_policy_ops_v80)==335*sizeof(uintptr_t),"MAC table layout");

int rvn_es_prepare(void)
{
    if (prepared) return EALREADY;
    for (const struct native_pac_fixup *p=rvn_es_fixups_begin;p<rvn_es_fixups_end;++p) {
        bool valid=native_contains(p->slot,8,(uintptr_t)rvn_es_const_begin,(uintptr_t)rvn_es_const_end) ||
            native_contains(p->slot,8,(uintptr_t)rvn_es_data_begin,(uintptr_t)rvn_es_data_end) ||
            native_contains(p->slot,8,(uintptr_t)rvn_es_ztv_begin,(uintptr_t)rvn_es_ztv_end);
        if (!valid || p->reserved || !p->target || p->key>3 || p->address_diversity>1 || *(uintptr_t*)p->slot)
            return EINVAL;
    }
    for (const struct native_pac_fixup *p=rvn_es_fixups_begin;p<rvn_es_fixups_end;++p)
        *(uintptr_t*)p->slot=native_sign_fixup(p);
    prepared=true;
    printf("RAVYN_ES: prepared %lu authenticated fixups\n",(unsigned long)(rvn_es_fixups_end-rvn_es_fixups_begin));
    return 0;
}

int rvn_es_mac_policy_register(struct mac_policy_conf *conf,mac_policy_handle_t *handle,void *data)
{
    if (!prepared || conf!=&rvn_es_policy_conf || data || !handle ||
        conf->mpc_runtime_flags || (void*)conf->mpc_ops!=(void*)rvn_es_policy_ops ||
        rvn_es_hooks_end-rvn_es_hooks_begin!=63)
        return EINVAL;
    unsigned next=0;
    for (unsigned i=0;i<335;i++) {
        uintptr_t expected=0;
        if (next<63 && rvn_es_hooks_begin[next].slot==i)
            expected=rvn_es_hooks_begin[next++].target;
        uintptr_t raw=rvn_es_policy_ops[i];
        __asm__ volatile(".arch_extension pauth\n\txpaci %0":"+r"(raw));
        if (raw!=expected) return EINVAL;
        host_ops.slots[i]=raw;
    }
    if (next!=63) return EINVAL;
    host_conf=*conf;
    host_conf.mpc_ops=(const struct mac_policy_ops*)(void*)&host_ops.typed;
    int result=mac_policy_register_v80(&host_conf,handle,data);
    if (!result) conf->mpc_runtime_flags|=MPC_RUNTIME_FLAG_REGISTERED;
    printf("RAVYN_ES: original policy=%s hooks=63 register=%d\n",conf->mpc_name,result);
    return result;
}
void rvn_es_sysctl_register(const struct sysctl_oid *source)
{
    ravyn_native_register_sysctl(source,rvn_es_sysctls_begin,rvn_es_sysctls_end,sysctls,3,"EndpointSecurity");
}
int rvn_es_responsible_proc(proc_t proc,proc_t *out)
{
    if (!proc || !out) return EINVAL;
    /* Darwin 19 keeps the responsibility identity on the process itself.
     * Return the referenced process the caller must release, as Quarantine does.
     */
    proc_lock(proc);
    pid_t pid=proc->p_responsible_pid;
    if (pid<=0) pid=proc_pid(proc);
    proc_unlock(proc);
    *out=proc_find(pid);
    return 0;
}

/* The pinned donor signs these two callback types with distinct IA
 * discriminators. Authenticate before passing to the plain ARM64 host ABI. */
static uintptr_t
rvn_es_callback(uintptr_t encoded, uintptr_t discriminator)
{
    uintptr_t target = rvn_provider_callback(encoded, discriminator,
        (uintptr_t)rvn_es_text_begin, (uintptr_t)rvn_es_text_end);
    if (!target) {
        printf("RAVYN_ES: rejected invalid authenticated callback\n");
    }
    return target;
}

kern_return_t
rvn_es_kernel_thread_start(thread_continue_t continuation, void *parameter, thread_t *thread)
{
    uintptr_t entry = rvn_es_callback((uintptr_t)continuation, 0xd507);
    if (!entry) {
        return KERN_INVALID_ARGUMENT;
    }
    printf("RAVYN_ES: translated kernel thread callback %p\n", (void *)entry);
    return kernel_thread_start((thread_continue_t)entry, parameter, thread);
}

thread_call_t
rvn_es_thread_call_allocate(thread_call_func_t function, thread_call_param_t parameter)
{
    uintptr_t entry = rvn_es_callback((uintptr_t)function, 0x73d8);
    return entry ? thread_call_allocate((thread_call_func_t)entry, parameter) : NULL;
}
