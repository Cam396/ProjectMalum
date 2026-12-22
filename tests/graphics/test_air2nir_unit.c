/* test_air2nir_unit.c - air2nir cases contributed from darwin-pi5 (tests/graphics/air-unit/int64.ll and
 * dp5_*.ll), pointers chosen among thread arrays (alloca_select.ll) and long shuffles (shuffle.ll).
 *
 * Usage: test_air2nir_unit AIRDIR
 *   AIRDIR holds the .bc files tests/air.sh assembles: int64.bc, alloca_select.bc, shuffle.bc,
 *   thread_memory.bc and dp5_*.bc from
 *   the .ll of the same name, and the pairs a draw needs, each linked into one module (llvm-link),
 *   as darwin-pi5 packs them into one library: dp5_as_pair.bc (dp5_as_vertex + dp5_as_fragment),
 *   dp5_caploop3x3_pair.bc and dp5_caploopbuf_pair.bc (dp5_caploop_vs + the fragment function).
 *
 * Each case must translate to the stage and bindings it names and QPU-compile: a fragment function
 * with its vertex partner when it has one (shared varyings), otherwise beside a trivial other stage.
 * The headers of the .ll files also give the expected values (darwin-pi5 reads its own back in
 * softpipe). This harness has no way to run a shader (the offline V3D back end only compiles and
 * validates command lists), so those values are not checked here. Nor is darwin-pi5's loop-iteration
 * cap, which this translator does not have: the caploop cases only translate and compile.
 *
 * A known failure is a translator gap, given as part of the error it must still fail with; the run
 * passes. If it starts to pass, or fails for another reason, the run fails so the note is updated.
 * A refused case must fail with the given error rather than give a wrong shader.
 * Each case runs in its own process, so one that crashes the back end is reported and the others
 * still run. */
#define main test_air2nir_main
#include "test_air2nir.c"
#undef main

#include <sys/wait.h>
#include <unistd.h>

#define ANY ~0u

struct unit_case {
   const char *file;    /* AIRDIR/<file>.bc */
   const char *name;    /* function to translate */
   const char *partner; /* vertex function of the same module drawn with it, or NULL */
   int stage;
   uint32_t buffers, tg_buffers, textures, render_targets; /* ANY: not checked */
   const char *known_failure; /* NULL, or part of the error a known failure gives */
   const char *refused;       /* NULL, or part of the error the case must be refused with */
};

static const struct unit_case cases[] = {
    /* 64-bit integer arithmetic whose 32-bit result needs the upper half (nir_lower_int64) */
    {"int64", "u64_umod", NULL, MESA_SHADER_COMPUTE, 0x7, 0, 0, 0, NULL},
    {"int64", "u64_mulhi", NULL, MESA_SHADER_COMPUTE, 0x7, 0, 0, 0, NULL},
    {"int64", "u64_addshr", NULL, MESA_SHADER_COMPUTE, 0x7, 0, 0, 0, NULL},
    /* buffer arguments whose metadata has no air.address_space */
    {"dp5_as_kernel", "as_kernel", NULL, MESA_SHADER_COMPUTE, 0x3, 0, 0, 0, NULL},
    {"dp5_as_threadgroup", "as_threadgroup", NULL, MESA_SHADER_COMPUTE, 0x1, 0x1, 0, 0, NULL},
    {"dp5_as_argbuf_constant", "as_argbuf_constant", NULL, MESA_SHADER_COMPUTE, 0x3, 0, 0, 0,
     /* argument buffers are not translated yet */
     "argument kind air.indirect_buffer not supported yet"},
    {"dp5_as_pair", "as_vertex", NULL, MESA_SHADER_VERTEX, 0x1, ANY, 0, ANY, NULL},
    {"dp5_as_pair", "as_fragment", "as_vertex", MESA_SHADER_FRAGMENT, 0x3, ANY, 0, 0x1, NULL},
    /* an image write and a uint4 render target 2 */
    {"dp5_image_write", "image_write", NULL, MESA_SHADER_COMPUTE, 0, 0, 0x1, 0, NULL},
    {"dp5_rt2uint", "rt2uint", NULL, MESA_SHADER_FRAGMENT, 0, ANY, 0, 0x4, NULL},
    /* texture.fence() between a write and the next read */
    {"texture_fence", "fence_twice", NULL, MESA_SHADER_COMPUTE, 0, 0, 0x1, 0, NULL},
    /* loops with a constant trip count (3x3) and one read from a buffer */
    {"dp5_caploop3x3_pair", "caploop_vs", NULL, MESA_SHADER_VERTEX, 0, ANY, 0, ANY, NULL},
    {"dp5_caploop3x3_pair", "caploop3x3", "caploop_vs", MESA_SHADER_FRAGMENT, 0, ANY, 0x1, 0x1, NULL},
    {"dp5_caploopbuf_pair", "caploopbuf", "caploop_vs", MESA_SHADER_FRAGMENT, 0x1, ANY, 0x1, 0x1, NULL},
    /* a pointer select or phi over two thread arrays, and choices that must be refused */
    {"alloca_select", "alloca_select", NULL, MESA_SHADER_COMPUTE, 0x3, 0, 0, 0, NULL},
    {"alloca_select", "alloca_phi", NULL, MESA_SHADER_COMPUTE, 0x3, 0, 0, 0, NULL},
    {"alloca_select", "alloca_select_ptrs", NULL, MESA_SHADER_COMPUTE, 0x7, 0, 0, 0, NULL},
    {"alloca_select", "alloca_select_tg", NULL, MESA_SHADER_COMPUTE, ANY, ANY, 0, 0, NULL,
     "select between pointers into different buffers"},
    {"alloca_select", "alloca_phi_tg", NULL, MESA_SHADER_COMPUTE, ANY, ANY, 0, 0, NULL,
     "phi of pointers into different"},
    {"alloca_select", "alloca_ptrs_late", NULL, MESA_SHADER_COMPUTE, ANY, ANY, 0, 0, NULL,
     "stored in grouped thread arrays after a load"},
    /* shuffles longer than Metal's vectors */
    {"shuffle", "shuffle_8", NULL, MESA_SHADER_COMPUTE, 0x3, 0, 0, 0, NULL},
    {"shuffle", "shuffle_6", NULL, MESA_SHADER_COMPUTE, 0x3, 0, 0, 0, NULL},
    {"shuffle", "shuffle_32", NULL, MESA_SHADER_COMPUTE, ANY, ANY, 0, 0, NULL, "a vector of 32 components"},
    /* a thread array over 16 KiB: indexed by the turns of short loops, and with any value */
    {"thread_memory", "big_loop", NULL, MESA_SHADER_COMPUTE, 0x3, 0, 0, 0, NULL},
    {"thread_memory", "big_runtime", NULL, MESA_SHADER_COMPUTE, ANY, ANY, 0, 0, NULL, "of 32768 bytes"},
    /* threadgroup memory: see check_alignment */
    {"thread_memory", "tg_apart_20", NULL, MESA_SHADER_COMPUTE, 0x3, 0, 0, 0, NULL},
    {"thread_memory", "tg_apart_16", NULL, MESA_SHADER_COMPUTE, 0x3, 0, 0, 0, NULL},
};

static nir_shader *
translate_case(struct mf_device *dev, const char *dir, const char *file, const char *name,
               struct mf_air_varyings *v, struct mf_air_info *info, char *err, size_t errlen)
{
   char path[1024];
   snprintf(path, sizeof(path), "%s/%s.bc", dir, file);
   size_t size;
   void *bc = read_file(path, &size);
   if (!bc) {
      snprintf(err, errlen, "cannot read %s", path);
      return NULL;
   }
   nir_shader *s = mf_air_to_nir(dev, bc, size, name, NULL, v, info, err, errlen);
   free(bc);
   return s;
}

static bool
mask_ok(const char *what, uint32_t got, uint32_t want, char *err, size_t errlen)
{
   if (want == ANY || got == want)
      return true;
   snprintf(err, errlen, "%s 0x%x, want 0x%x", what, got, want);
   return false;
}

/* Translate and compile one case; on failure 'err' says why. */
static bool
run_case(struct mf_device *dev, const char *dir, const struct unit_case *c, char *err, size_t errlen)
{
   struct mf_air_varyings v = { 0 };
   struct mf_air_info vi, info;
   nir_shader *vs = NULL;
   if (c->partner) {
      vs = translate_case(dev, dir, c->file, c->partner, &v, &vi, err, errlen);
      if (!vs)
         return false;
   }
   nir_shader *s = translate_case(dev, dir, c->file, c->name, &v, &info, err, errlen);
   if (!s)
      return false;
   if (info.stage != c->stage) {
      snprintf(err, errlen, "stage %d, want %d", info.stage, c->stage);
      return false;
   }
   if (!mask_ok("buffers", info.buffer_mask, c->buffers, err, errlen) ||
       !mask_ok("threadgroup buffers", info.tg_buffer_mask, c->tg_buffers, err, errlen) ||
       !mask_ok("textures", info.texture_mask, c->textures, err, errlen) ||
       !mask_ok("render targets", info.render_target_mask, c->render_targets, err, errlen))
      return false;
   struct mf_render_pipeline p;
   struct mf_compute_pipeline cp;
   bool q;
   if (vs)
      q = mf_pipeline_compile(dev, vs, s, 0, NULL, false, false, &p, g_compile_log);
   else
      q = compile_check(dev, s, &info, &p, &cp);
   if (!q) {
      snprintf(err, errlen, "QPU compile failed");
      return false;
   }
   if (info.stage == MESA_SHADER_COMPUTE)
      snprintf(err, errlen, "%u QPU instructions", cp.cs.qpu_count);
   else
      snprintf(err, errlen, "%s%u QPU instructions (vs %u, fs %u)", vs ? "with its vertex function, " : "",
               info.stage == MESA_SHADER_VERTEX ? p.vs.qpu_count : p.fs.qpu_count, p.vs.qpu_count,
               p.fs.qpu_count);
   return true;
}

/* A float4 may be one access only where the address is known to be a multiple of 16: V3D's vector
 * accesses wrap at 16 bytes (Mesa, nir_to_vir.c), and MetalPerformanceShaders calls float4s that are
 * 20 bytes apart 16-byte aligned. 'want': the alignment each of the two accesses must have. Returns the
 * number of QPU instructions. */
static unsigned check_alignment(struct mf_device *dev, const char *dir, const char *file, const char *name,
                                unsigned want) {
    struct mf_air_varyings v = {0};
    struct mf_air_info info;
    char err[256] = "";
    nir_shader *s = translate_case(dev, dir, file, name, &v, &info, err, sizeof(err));
    CHECK(s, "%s: %s", name, err);
    if (!s) return 0;
    nir_opt_load_store_update_alignments(s); /* as mfcs and mfv3d do */
    unsigned seen = 0;
    nir_foreach_block(block, nir_shader_get_entrypoint(s)) {
        nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic) continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            const bool shared =
                in->intrinsic == nir_intrinsic_load_shared || in->intrinsic == nir_intrinsic_store_shared;
            const bool buffer = in->intrinsic == nir_intrinsic_load_ssbo ||
                                in->intrinsic == nir_intrinsic_store_ssbo ||
                                in->intrinsic == nir_intrinsic_load_ubo;
            if (strcmp(file, "thread_memory") ? !buffer : !shared) continue;
            const unsigned align =
                nir_combined_align(nir_intrinsic_align_mul(in), nir_intrinsic_align_offset(in));
            CHECK(want == 16 ? align >= 16 : align == want, "%s: %s has alignment %u, want %u", name,
                  nir_intrinsic_infos[in->intrinsic].name, align, want);
            seen++;
        }
    }
    CHECK(seen == 2, "%s: %u accesses, want 2", name, seen);
    struct mf_render_pipeline p;
    struct mf_compute_pipeline cp;
    const bool ok = compile_check(dev, s, &info, &p, &cp); /* takes s */
    CHECK(ok, "%s: QPU compile failed", name);
    const unsigned count = ok ? cp.cs.qpu_count : 0;
    if (ok) mf_compute_destroy(dev, &cp);
    printf("%s: %u accesses looked at, alignment %u wanted, %u QPU instructions\n", name, seen, want, count);
    return count;
}

/* run_case in a child process: true if it passed; 'msg' holds its message or how it died */
static bool
run_isolated(struct mf_device *dev, const char *dir, const struct unit_case *c, char *msg, size_t msglen)
{
   int fd[2];
   fflush(NULL);
   if (pipe(fd) != 0) {
      snprintf(msg, msglen, "pipe failed");
      return false;
   }
   const pid_t pid = fork();
   if (pid == 0) {
      close(fd[0]);
      char err[256] = "";
      const bool ok = run_case(dev, dir, c, err, sizeof(err));
      ssize_t n = write(fd[1], err, strlen(err));
      (void)n;
      close(fd[1]);
      _exit(ok ? 0 : 1);
   }
   close(fd[1]);
   size_t len = 0;
   ssize_t n;
   while (pid > 0 && len + 1 < msglen && (n = read(fd[0], msg + len, msglen - 1 - len)) > 0)
      len += (size_t)n;
   msg[len] = 0;
   close(fd[0]);
   int status = 0;
   if (pid < 0 || waitpid(pid, &status, 0) != pid) {
      snprintf(msg, msglen, "fork failed");
      return false;
   }
   if (WIFSIGNALED(status)) {
      snprintf(msg + len, msglen - len, "%scrashed with signal %d", len ? "; " : "", WTERMSIG(status));
      return false;
   }
   return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int
main(int argc, char **argv)
{
   if (argc < 2) {
      fprintf(stderr, "usage: %s AIRDIR\n", argv[0]);
      return 2;
   }
   struct mf_offline backend;
   mf_offline_init(&backend);
   struct mf_device dev;
   if (!mf_device_init(&dev, &mf_offline_ops, &backend))
      return 1;
   g_compile_log = fopen("/dev/null", "w");
   unsigned known = 0;
   for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      const struct unit_case *c = &cases[i];
      char msg[512];
      const bool ok = run_isolated(&dev, argv[1], c, msg, sizeof(msg));
      if (c->refused) {
         const bool refused = !ok && strstr(msg, c->refused);
         CHECK(refused, "%s must be refused with '%s' (got '%s')", c->name, c->refused, msg);
         printf("%s %s: refused: %s\n", refused ? "OK   " : "FAIL ", c->name, msg);
      } else if (c->known_failure) {
         const bool as_known = !ok && strstr(msg, c->known_failure);
         CHECK(as_known, "%s: known failure '%s' %s: update the note", c->name, c->known_failure,
               ok ? "now passes" : "fails for another reason");
         known += as_known;
         printf("%s %s: %s\n", as_known ? "XFAIL" : ok ? "XPASS" : "FAIL ", c->name, msg);
      } else {
         CHECK(ok, "%s: %s", c->name, msg);
         printf("%s %s: %s\n", ok ? "OK   " : "FAIL ", c->name, msg);
      }
   }
   check_alignment(&dev, argv[1], "thread_memory", "tg_apart_20", 4);
   check_alignment(&dev, argv[1], "thread_memory", "tg_apart_16", 16);
   const unsigned apart = check_alignment(&dev, argv[1], "buffer_alignment", "device_apart_20", 4);
   check_alignment(&dev, argv[1], "buffer_alignment", "constant_apart_20", 4);
   const unsigned aligned = check_alignment(&dev, argv[1], "buffer_alignment", "device_apart_16", 16);
   CHECK(aligned < apart, "float4s known to be aligned take %u instructions, unaligned ones %u", aligned, apart);
   if (failures)
      printf("FAILED: %d failure(s)\n", failures);
   else
      printf("PASSED (%u known failure(s))\n", known);
   return failures ? 1 : 0;
}
