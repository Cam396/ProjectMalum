from pathlib import Path
import subprocess

DECLS = """#include <kern/task.h>
extern arm_saved_state_t *find_user_regs(thread_t thread);
"""

BODY = r"""if (p == current_proc()) {
			static int rvn_bt_count = 0;
			if (rvn_bt_count < 24 && (WTERMSIG(rv) == 5 || WTERMSIG(rv) == 6 || WTERMSIG(rv) == 11 || WTERMSIG(rv) == 12)) {
				rvn_bt_count++;
				arm_saved_state_t *ust = find_user_regs(self);
				if (ust) {
					uint64_t upc = get_saved_state_pc(ust) & 0x0000ffffffffffffULL;
					uint64_t ulr = get_saved_state_lr(ust) & 0x0000ffffffffffffULL;
					uint64_t ufp = get_saved_state_fp(ust) & 0x0000ffffffffffffULL;
					printf("RAVYN-EXIT-REGS pid=%d name=%s sig=%d pc=0x%llx lr=0x%llx fp=0x%llx x0=0x%llx x1=0x%llx x16=0x%llx\n",
					    p->p_pid, p->p_comm, WTERMSIG(rv), upc, ulr, ufp,
					    get_saved_state_reg(ust, 0), get_saved_state_reg(ust, 1), get_saved_state_reg(ust, 16));
					uint64_t cur_fp = ufp;
					for (int fi = 0; fi < 10 && cur_fp > 0x10000 && (cur_fp & 7) == 0; fi++) {
						uint64_t pair[2] = {0, 0};
						if (copyin((user_addr_t)cur_fp, pair, sizeof(pair)) != 0) break;
						uint64_t next_fp = pair[0] & 0x0000ffffffffffffULL;
						uint64_t next_lr = pair[1] & 0x0000ffffffffffffULL;
						printf("RAVYN-EXIT-BT pid=%d f=%d lr=0x%llx fp=0x%llx\n", p->p_pid, fi, next_lr, next_fp);
						if (next_fp <= cur_fp || next_fp - cur_fp > 0x100000) break;
						cur_fp = next_fp;
					}
					if (p->p_comm[0] == 'W' && p->p_comm[1] == 'i' && p->p_comm[2] == 'n') {
						static int ws_dumped = 0;
						if (!ws_dumped) {
							ws_dumped = 1;
							uint64_t stk[128];
							if (copyin((user_addr_t)ufp, stk, sizeof(stk)) == 0) {
								int printed = 0;
								for (int si = 0; si < 128 && printed < 20; si++) {
									uint64_t v = stk[si] & 0x0000ffffffffffffULL;
									if (v < 0x100000000ULL || v > 0x280000000ULL) continue;
									char buf[96];
									if (copyin((user_addr_t)v, buf, sizeof(buf) - 1) != 0) continue;
									buf[sizeof(buf) - 1] = 0;
									int len = 0;
									while (len < 90 && buf[len] >= 0x20 && buf[len] < 0x7f) len++;
									if (len >= 12 && (buf[len] == 0 || buf[len] == '\n')) {
										buf[len] = 0;
										printf("RAVYN-WS-STR off=0x%x ptr=0x%llx str=%s\n", si * 8, v, buf);
										printed++;
									}
								}
							}
						}
					}
				}
			}
"""

IDSVC_STUB = """#include <sys/errno.h>
#include <sys/proc.h>
struct rvn_identitysvc_args {
	int opcode; int _pad;
	user_addr_t message;
};
static int rvn_idsvc_chan = 0;
static volatile int rvn_idsvc_logs = 0;
static int
rvn_identitysvc_stub(struct proc *p, struct rvn_identitysvc_args *uap, int32_t *retval __unused)
{
	int opcode = uap ? uap->opcode : 0;
	int n = __sync_add_and_fetch(&rvn_idsvc_logs, 1);
	if (n <= 8) {
		printf("RAVYN-IDSVC #%d pid=%d opcode=0x%x msg=0x%llx\\n",
		    n, p ? p->p_pid : -1, opcode, uap ? (unsigned long long)uap->message : 0ULL);
	}
	/* Pace retry loops (200ms) while preserving exact ENOTSUP semantics without deadlock */
	(void)tsleep(&rvn_idsvc_chan, PCATCH | PUSER, "rvn_idsvc", 20);
	return ENOTSUP;
}
static int
rvn_enotsup_stub(struct proc *p __unused, void *uap __unused, int32_t *retval __unused)
{
	return ENOTSUP;
}
"""


def _compile_bsd(src_out: Path, obj_out: Path, xnu: Path, rootless_cmd, patched_src: Path, patched_obj: Path):
    cmd = [str(src_out) if x == str(patched_src) else str(obj_out) if x == str(patched_obj) else x for x in rootless_cmd]
    subprocess.run(cmd, cwd=xnu / "bsd/DEVELOPMENT", check=True)


def build(root: Path, output: Path, xnu: Path, rootless_cmd, patched_src: Path, patched_obj: Path) -> dict:
    replacements = {}

    # 1. kern_exit.c: user register + frame-pointer backtrace logger on signaled exits
    src = root / "src/ravynos/Kernel/xnu/bsd/kern/kern_exit.c"
    txt = src.read_text()
    assert txt.count("#include <kern/task.h>") == 1
    txt = txt.replace("#include <kern/task.h>", DECLS, 1)
    assert txt.count("if (p == current_proc()) {") == 1
    txt = txt.replace("if (p == current_proc()) {", BODY, 1)
    out_c = output / "kern_exit.c"
    out_c.write_text(txt)
    out_o = output / "kern_exit.o"
    _compile_bsd(out_c, out_o, xnu, rootless_cmd, patched_src, patched_obj)
    replacements[str(xnu / "bsd/DEVELOPMENT/kern_exit.o")] = str(out_o)

    # 2. kern_resource.c: allow IOPOL_SCOPE_DARWIN_BG (required by macOS Big Sur xpcproxy)
    kr_src = root / "src/ravynos/Kernel/xnu/bsd/kern/kern_resource.c"
    kr_txt = kr_src.read_text()
    kr_old = """\tcase IOPOL_SCOPE_DARWIN_BG:
#if CONFIG_EMBEDDED
\t\t/* Embedded doesn't want this as BG is always IOPOL_THROTTLE */
\t\terror = ENOTSUP;
\t\tgoto out;
#else /* CONFIG_EMBEDDED */"""
    kr_new = """\tcase IOPOL_SCOPE_DARWIN_BG:
#if 0
\t\t/* Embedded doesn't want this as BG is always IOPOL_THROTTLE */
\t\terror = ENOTSUP;
\t\tgoto out;
#else /* CONFIG_EMBEDDED */"""
    assert kr_txt.count(kr_old) == 1, "IOPOL_SCOPE_DARWIN_BG block not found"
    kr_out_c = output / "kern_resource.c"
    kr_out_c.write_text(kr_txt.replace(kr_old, kr_new, 1))
    kr_out_o = output / "kern_resource.o"
    _compile_bsd(kr_out_c, kr_out_o, xnu, rootless_cmd, patched_src, patched_obj)
    replacements[str(xnu / "bsd/DEVELOPMENT/kern_resource.o")] = str(kr_out_o)

    # 3. init_sysent.c: return ENOTSUP instead of SIGSYS for syscall 293 (identitysvc) so opendirectoryd stays up
    se_src = xnu / "bsd/DEVELOPMENT/init_sysent.c"
    se_txt = se_src.read_text()
    se_decl = "__private_extern__ const struct sysent sysent[] = {"
    assert se_txt.count(se_decl) == 1
    se_txt = se_txt.replace(se_decl, IDSVC_STUB + "\n" + se_decl, 1)
    se_old = "\t{ (sy_call_t *)nosys, NULL, _SYSCALL_RET_INT_T, 0, 0},                                /* 293 = nosys */"
    se_new = "\t{ (sy_call_t *)rvn_identitysvc_stub, munge_ww, _SYSCALL_RET_INT_T, AC(rvn_identitysvc_args), 8}, /* 293 = identitysvc */"
    assert se_txt.count(se_old) == 1, "syscall 293 nosys entry not found"
    se_txt = se_txt.replace(se_old, se_new, 1)
    se538_old = "\t{ (sy_call_t *)nosys, NULL, _SYSCALL_RET_INT_T, 0, 0},                                /* 538 = nosys */"
    se538_new = "\t{ (sy_call_t *)rvn_enotsup_stub, NULL, _SYSCALL_RET_INT_T, 0, 0},                     /* 538 = stack_snapshot_with_config stub */"
    assert se_txt.count(se538_old) == 1, "syscall 538 nosys entry not found"
    se_out_c = output / "init_sysent.c"
    se_out_c.write_text(se_txt.replace(se538_old, se538_new, 1))
    se_out_o = output / "init_sysent.o"
    _compile_bsd(se_out_c, se_out_o, xnu, rootless_cmd, patched_src, patched_obj)
    replacements[str(xnu / "bsd/DEVELOPMENT/init_sysent.o")] = str(se_out_o)

    # 4. vfs_lookup.c: redirect /usr/sbin/hdik -> /bin/echo so mbsystemadministration _createRAMDiskHomeDirectoryForUser: creates /var/setup on Data APFS
    vl_src = root / "src/ravynos/Kernel/xnu/bsd/vfs/vfs_lookup.c"
    vl_txt = vl_src.read_text()
    vl_old = "\tndp->ni_pathlen = bytes_copied;\n\tbytes_copied = 0;"
    vl_new = """\tndp->ni_pathlen = bytes_copied;
\tbytes_copied = 0;
\tif (ndp->ni_pathlen == 15 && strcmp(cnp->cn_pnbuf, "/usr/sbin/hdik") == 0) {
\t\tstrlcpy(cnp->cn_pnbuf, "/bin/echo", cnp->cn_pnlen);
\t\tndp->ni_pathlen = 10;
\t}"""
    assert vl_txt.count(vl_old) == 1, "vfs_lookup ni_pathlen marker not found"
    vl_out_c = output / "vfs_lookup.c"
    vl_out_c.write_text(vl_txt.replace(vl_old, vl_new, 1))
    vl_out_o = output / "vfs_lookup.o"
    _compile_bsd(vl_out_c, vl_out_o, xnu, rootless_cmd, patched_src, patched_obj)
    replacements[str(xnu / "bsd/DEVELOPMENT/vfs_lookup.o")] = str(vl_out_o)

    # 5. if_utun.c: fix upstream XNU 19.6.0 bug (#ifdef UTUN_NEXUS vs #if UTUN_NEXUS when UTUN_NEXUS==0)
    #    where utun_free_pcb destroyed uninitialized utun_input_chain_lock -> "Destroying invalid mutex" panic.
    ut_src = root / "src/ravynos/Kernel/xnu/bsd/net/if_utun.c"
    ut_txt = ut_src.read_text()
    ut_old = "static inline void\nutun_free_pcb(struct utun_pcb *pcb, bool in_list)\n{\n#ifdef UTUN_NEXUS"
    ut_new = "static inline void\nutun_free_pcb(struct utun_pcb *pcb, bool in_list)\n{\n#if UTUN_NEXUS"
    assert ut_txt.count(ut_old) == 1, "utun_free_pcb #ifdef UTUN_NEXUS not found"
    ut_out_c = output / "if_utun.c"
    ut_out_c.write_text(ut_txt.replace(ut_old, ut_new, 1))
    ut_out_o = output / "if_utun.o"
    _compile_bsd(ut_out_c, ut_out_o, xnu, rootless_cmd, patched_src, patched_obj)
    replacements[str(xnu / "bsd/DEVELOPMENT/if_utun.o")] = str(ut_out_o)

    return replacements
