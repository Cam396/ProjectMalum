// SPDX-License-Identifier: MIT
/* The shader store on a disk that doesn't answer. Here close() waits until the test lets it go on, as it does on a
 * slow disk. Compiling, dispatching, creating pipelines and storing more than may wait all have to go on meanwhile,
 * without the driver's lock being held and without looking for files that aren't there, and afterwards every file has
 * to be there and whole. A process killed during a write leaves no entry behind. */
#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
#include "nir.h"
#include "mfv3d.h"
#include "mfv3d_offline.h"

static struct nir_shader *translate_unlocked(struct mf_device *dev, const void *bitcode, size_t size, const char *name,
                                    const void *constants, const void *linked, unsigned linked_count,
                                    void *varyings, void *info, char *err, size_t err_size);
static bool compile_unlocked(struct mf_device *dev, nir_shader *s, uint32_t tex32, struct mf_compute_pipeline *out,
                    FILE *log);
#include "air2nir.h"
#define mf_air_to_nir_linked(dev, bc, size, name, fc, linked, n, vary, info, err, err_size)                  \
   translate_unlocked(dev, bc, size, name, fc, linked, n, vary, info, err, err_size)
#define mf_compute_compile compile_unlocked
#include "mfcs.c"
#undef mf_compute_compile
#undef mf_air_to_nir_linked

#define CHECK(x)                                                                                             \
   do {                                                                                                      \
      if (!(x)) {                                                                                            \
         fprintf(stderr, "FAIL slow store, line %d: %s\n", __LINE__, #x);                                    \
         _exit(1);                                                                                           \
      }                                                                                                      \
   } while (0)

static struct mf_offline gpu;
static atomic_uint compiles;

/* ---- the disk ---- */
static pthread_mutex_t disk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t disk_changed = PTHREAD_COND_INITIALIZER;
static bool stuck;
static unsigned closing; /* close() calls that wait */
static pthread_t test_thread;

static char dir[] = "/tmp/malum-slow-store-XXXXXX";
static atomic_uint missed; /* files of the store that were looked for in vain */
int real_open(const char *path, int flags, ...) __asm("_open$NOCANCEL");
int open(const char *path, int flags, ...)
{
   va_list args;
   va_start(args, flags);
   const int mode = flags & O_CREAT ? va_arg(args, int) : 0;
   va_end(args);
   const int fd = real_open(path, flags, mode);
   if (fd < 0 && errno == ENOENT && !strncmp(path, dir, strlen(dir))) missed++;
   return fd;
}

int real_close(int fd) __asm("_close$NOCANCEL");
int close(int fd)
{
   struct stat st;
   /* only files being written: the store's */
   if ((fcntl(fd, F_GETFL) & O_ACCMODE) == O_WRONLY && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
      CHECK(!pthread_equal(pthread_self(), test_thread));
      pthread_mutex_lock(&disk);
      closing++;
      pthread_cond_broadcast(&disk_changed);
      while (stuck) pthread_cond_wait(&disk_changed, &disk);
      closing--;
      pthread_mutex_unlock(&disk);
   }
   return real_close(fd);
}

static void set_stuck(bool on)
{
   pthread_mutex_lock(&disk);
   stuck = on;
   pthread_cond_broadcast(&disk_changed);
   pthread_mutex_unlock(&disk);
}

static void wait_held(void)
{
   pthread_mutex_lock(&disk);
   while (!closing) pthread_cond_wait(&disk_changed, &disk);
   pthread_mutex_unlock(&disk);
}

/* ---- the compilers, which must not run under the driver's lock ---- */
static void check_unlocked(void)
{
   /* The other thread may have it for a moment. If this one has it, it never comes free. */
   int busy, tries = 0;
   while ((busy = pthread_mutex_trylock(&g_lock)) && ++tries < 10000) usleep(1000);
   CHECK(!busy);
   pthread_mutex_unlock(&g_lock);
}

static struct nir_shader *translate_unlocked(struct mf_device *dev, const void *bitcode, size_t size, const char *name,
                                    const void *constants, const void *linked, unsigned linked_count,
                                    void *varyings, void *info, char *err, size_t err_size)
{
   check_unlocked();
   return mf_air_to_nir_linked(dev, bitcode, size, name, constants, linked, linked_count, varyings, info, err,
                               err_size);
}

static bool compile_unlocked(struct mf_device *dev, nir_shader *s, uint32_t tex32, struct mf_compute_pipeline *out,
                    FILE *log)
{
   check_unlocked();
   compiles++;
   return mf_compute_compile(dev, s, tex32, out, log);
}

/* ---- the driver ---- */
static void *module;
static size_t module_size;
static struct mf_bo *out;

static void count_files(unsigned *entries, unsigned *unfinished)
{
   *entries = *unfinished = 0;
   DIR *d = opendir(dir);
   CHECK(d);
   for (struct dirent *e; (e = readdir(d));) {
      if (e->d_name[0] == '.') continue;
      if (strstr(e->d_name, ".tmp")) ++*unfinished;
      else ++*entries;
   }
   closedir(d);
}

static struct mf_perf_counters perf(void)
{
   struct mf_perf_counters c;
   mf_perf_take_reset(&c);
   return c;
}

/* Every kernel in groups of three sizes. */
static void dispatch_all(void)
{
   static const char *const kernels[] = { "grid", "group", "nominal", "index" };
   for (unsigned k = 0; k < 4; ++k) {
      char err[512] = "";
      struct mfcs_pipeline *p =
         mfcs_pipeline_create(module, module_size, kernels[k], NULL, err, sizeof(err));
      if (!p) fprintf(stderr, "%s\n", err);
      CHECK(p);
      for (uint32_t side = 2; side <= 8; side *= 2) {
         struct mfcs_bindings b = { .buffers[0] = { .handle = out->handle, .va = out->offset, .size = out->size } };
         const uint32_t groups[3] = { 2, 2, 1 }, tg[3] = { side, side, 1 };
         const bool ok = mfcs_dispatch(p, &b, groups, tg, NULL, err, sizeof(err));
         if (!ok) fprintf(stderr, "%s\n", err);
         CHECK(ok);
         check_unlocked();
      }
      mfcs_pipeline_destroy(p);
   }
}

static void *dispatch_thread(void *arg)
{
   (void)arg;
   dispatch_all();
   return NULL;
}

static void *let_go(void *arg)
{
   (void)arg;
   usleep(200000);
   set_stuck(false);
   return NULL;
}

/* A second process is killed while it writes its first file. */
static void check_kill(const char *self)
{
   unsigned entries, unfinished;
   const pid_t child = fork();
   CHECK(child >= 0);
   if (!child) {
      execl(self, self, dir, (char *)NULL);
      _exit(3);
   }
   int status = 0;
   CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
   count_files(&entries, &unfinished);
   CHECK(!entries && unfinished == 1);
}

int main(int argc, char **argv)
{
   alarm(120); /* whatever waits for the disk here would wait forever */
   test_thread = pthread_self();
   mf_offline_init(&gpu);
   CHECK(mfcs_init_backend(&mf_offline_ops, &gpu));
   FILE *f = fopen("grid_size.bc", "rb");
   CHECK(f);
   module = malloc(1 << 16);
   module_size = fread(module, 1, 1 << 16, f);
   fclose(f);
   out = mf_bo_create(&g_dev, 64 * 64 * 4 * 16, "out");
   if (argc > 1) { /* the process that is killed */
      CHECK(mfcs_set_shader_cache_dir(argv[1]));
      set_stuck(true);
      dispatch_all();
      wait_held();
      kill(getpid(), SIGKILL);
   }
   CHECK(mkdtemp(dir));
   check_kill(argv[0]);

   /* all of it while the first file is stuck, from two threads */
   unsigned entries, unfinished;
   CHECK(mfcs_set_shader_cache_dir(dir));
   set_stuck(true);
   perf();
   dispatch_all();
   wait_held();
   pthread_t other;
   CHECK(pthread_create(&other, NULL, dispatch_thread, NULL) == 0);
   dispatch_all();
   CHECK(pthread_join(other, NULL) == 0);
   struct mf_perf_counters c = perf();
   const unsigned built = c.builds;
   CHECK(built >= 4 && !c.stored && c.mem_hits && !c.disk_hits);
   CHECK(c.builds + c.mem_hits == compiles);
   count_files(&entries, &unfinished);
   CHECK(!entries && unfinished == 2); /* the killed one's and this one */
   CHECK(!missed);

   /* then all of it arrives */
   set_stuck(false);
   mf_shader_cache_flush(&g_dev);
   count_files(&entries, &unfinished);
   CHECK(entries == built && unfinished == 1 && perf().stored == built);

   /* what this process stored it finds again */
   uint8_t digest[32] = { 0, 1 };
   size_t length = 0;
   CHECK(!mf_air_cache_read(&g_dev, digest, &length));
   mf_air_cache_write(&g_dev, digest, "stored", 6);
   mf_shader_cache_flush(&g_dev);
   void *again = mf_air_cache_read(&g_dev, digest, &length);
   CHECK(again && length == 6 && !memcmp(again, "stored", 6) && !missed);
   free(again);
   digest[1] = 0;

   /* a fresh cache finds everything there */
   mf_shader_cache_free(&g_dev);
   CHECK(mfcs_set_shader_cache_dir(dir));
   dispatch_all();
   c = perf();
   CHECK(!c.builds && c.disk_hits == built);

   /* more than may wait is dropped, not waited for: 16 MiB of 4 MiB each */
   const size_t big = 4u << 20;
   uint8_t *data = malloc(big);
   memset(data, 0x5a, big);
   set_stuck(true);
   for (digest[0] = 0; digest[0] < 12; ++digest[0]) mf_air_cache_write(&g_dev, digest, data, big);
   wait_held();
   check_unlocked();
   /* freeing the cache writes what is waiting */
   CHECK(pthread_create(&other, NULL, let_go, NULL) == 0);
   mf_shader_cache_free(&g_dev);
   CHECK(pthread_join(other, NULL) == 0);
   CHECK(mfcs_set_shader_cache_dir(dir));
   for (digest[0] = 0; digest[0] < 12; ++digest[0]) {
      size_t n = 0;
      uint8_t *back = mf_air_cache_read(&g_dev, digest, &n);
      CHECK((back != NULL) == (digest[0] < 4));
      CHECK(!back || (n == big && !memcmp(back, data, big)));
      free(back);
   }
   free(data);
   free(module);
   mf_bo_destroy(&g_dev, out);
   printf("PASS slow store: %u shaders built and used while the disk stands still, all stored afterwards\n", built);
   return 0;
}
