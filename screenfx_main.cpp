// screenfx v0.1 (trace + force test)
// Goal: let the player decide what the screener does after a ball screen: roll to the basket, pop (open up for the pass and shoot),
// or fake the screen and slip / drive.  The game picks the screener's action in BHV_TriggerScreenLaunch(actor, SCREEN_ACTION).
// v0.1 does two things:
//   1. TRACE: logs the screen / pick functions with their arguments, so the SCREEN_ACTION numbers can be matched to what you see
//      (screener rolls, pops or slips).
//   2. FORCE TEST: if <app files dir>/screenfx.cfg contains   force_action=N   (N = 0..5)   every screen launch uses action N.
//      Try N = 0,1,2,3,4,5 one at a time (edit the file, the lib re-reads it every second), see what the screener does, and
//      tell me which number is roll / pop / slip.  force_action=-1 (or no file) = game behaviour untouched.
// Log file: <app files dir>/screenfx.log   (Android/data/<package>/files/screenfx.log)
//
// How it hooks: patches the game lib's own import slots (GOT) - no inline hooks, no code is overwritten.
#include <android/log.h>
#include <ctype.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <utility>

#define TAG "screenfx"
#define GAME_LIB_DEFAULT "libnba2k20_clean_opt.so"
// ---------------------------------------------------------------- paths + log
static char g_pkg[128] = "";
static char g_cfgPath[300] = "";
static char g_logPath[300] = "/storage/emulated/0/Android/data/screenfx.log";
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static struct timespec g_t0;

static void init_paths() {
  static bool done = false; if (done) return; done = true;
  clock_gettime(CLOCK_MONOTONIC, &g_t0);
  char cmd[128] = {0};
  if (FILE *f = fopen("/proc/self/cmdline", "r")) { size_t n = fread(cmd, 1, sizeof cmd - 1, f); cmd[n] = 0; fclose(f); }
  bool ok = cmd[0] != 0;
  for (const char *p = cmd; *p && ok; p++) if (!(isalnum((unsigned char)*p) || *p == '.' || *p == '_')) ok = false;
  if (!ok) return;
  snprintf(g_pkg, sizeof g_pkg, "%s", cmd);
  snprintf(g_logPath, sizeof g_logPath, "/storage/emulated/0/Android/data/%s/files/screenfx.log", cmd);
  snprintf(g_cfgPath, sizeof g_cfgPath, "/storage/emulated/0/Android/data/%s/files/screenfx.cfg", cmd);
}
static double now_s() {
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return (t.tv_sec - g_t0.tv_sec) + (t.tv_nsec - g_t0.tv_nsec) / 1e9;
}
static void logf_(const char *fmt, ...) {
  init_paths();
  char buf[360];
  va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
  __android_log_print(ANDROID_LOG_INFO, TAG, "%s", buf);
  pthread_mutex_lock(&g_mu);
  FILE *f = fopen(g_logPath, "a");
  if (!f && g_pkg[0]) {                                   // the files folder may not exist yet: create it, then retry
    char d[300]; snprintf(d, sizeof d, "/storage/emulated/0/Android/data/%s", g_pkg); mkdir(d, 0771);
    snprintf(d, sizeof d, "/storage/emulated/0/Android/data/%s/files", g_pkg); mkdir(d, 0771);
    f = fopen(g_logPath, "a");
    if (!f) { snprintf(d, sizeof d, "/data/data/%s/files/screenfx.log", g_pkg); f = fopen(d, "a"); }   // last resort: private folder
  }
  if (f) { fprintf(f, "[%8.3f] %s\n", now_s(), buf); fclose(f); }
  pthread_mutex_unlock(&g_mu);
}

// ---------------------------------------------------------------- config (re-read about once a second)
static volatile int g_force = -1;
static void cfg_poll() {
  static double last = -10; const double t = now_s();
  if (t - last < 1.0) return;
  last = t;
  if (!g_cfgPath[0]) return;
  int v = -1;
  if (FILE *f = fopen(g_cfgPath, "r")) {
    char ln[96];
    while (fgets(ln, sizeof ln, f)) { int n; if (sscanf(ln, " force_action = %d", &n) == 1) v = n; }
    fclose(f);
  }
  if (v < -1 || v > 5) v = -1;
  if (v != g_force) { g_force = v; logf_("config: force_action = %d%s", v, v < 0 ? " (off)" : ""); }
}

// ---------------------------------------------------------------- trace table
struct Hook { const char *name; const char *sym; void *orig; unsigned logged; };
enum { H_LAUNCH, H_COUNT_ };
static Hook H[] = {
  {"BHV_TriggerScreenLaunch", "_Z23BHV_TriggerScreenLaunchP12AI_NBA_ACTOR13SCREEN_ACTION"},
  {"AI_SwitchUserPickCommand", "_Z24AI_SwitchUserPickCommand11CON_COMMAND"},
  {"AI_ClearUserPickCommand", "_Z23AI_ClearUserPickCommandv"},
  {"AI_LogUserPickCommand", "_Z21AI_LogUserPickCommandP9AI_PLAYER5_bool"},
  {"EVT_PickAndPop", "_Z14EVT_PickAndPopP9AI_PLAYERS0_"},
  {"EVT_PickAndRoll", "_Z15EVT_PickAndRollP9AI_PLAYERS0_22HIS_PICK_AND_ROLL_TYPE"},
  {"EVT_PickStarted", "_Z15EVT_PickStartedP12AI_NBA_ACTOR"},
  {"BHV_HandleScreenSlip", "_Z20BHV_HandleScreenSlipP12AI_NBA_ACTOR"},
  {"BHV_SetScreenChosenBranch", "_Z25BHV_SetScreenChosenBranchP12AI_NBA_ACTORi"},
  {"BHV_RunBallScreen", "_Z17BHV_RunBallScreenP9AI_PLAYERS0_5_boolS1_18CALL_FOR_PICK_TYPES1_"},
  {"BHV_RunUseBallScreen", "_Z20BHV_RunUseBallScreenP9AI_PLAYERS0_5_bool"},
  {"BHV_RunUseBallScreenPlay", "_Z24BHV_RunUseBallScreenPlayP9AI_PLAYERS0_PKDv4_f5_boolS4_i"},
  {"BHV_RunOffballScreen", "_Z20BHV_RunOffballScreenP9AI_PLAYERS0_16SCREEN_DIRECTION"},
  {"BHV_RunScreenAway", "_Z17BHV_RunScreenAwayP9AI_PLAYER"},
  {"BHV_RunReadScreenAndReact", "_Z25BHV_RunReadScreenAndReactP9AI_PLAYER"},
  {"BHV_FindPlayerToScreenFor", "_Z25BHV_FindPlayerToScreenForP9AI_PLAYERj"},
  {"STA_HandlePickAndRoll", "_Z21STA_HandlePickAndRollP9AI_PLAYER"},
  {"PRC_HandlePickAndRollSet", "_Z24PRC_HandlePickAndRollSetP9AI_PLAYERS0_S0_"},
  {"CCH_HandlePickEnded", "_Z19CCH_HandlePickEndedP9AI_PLAYER"},
  {"Play_HandlePickEnded", "_Z20Play_HandlePickEndedP9PLAY_INFOP9AI_PLAYER"},
};
static const int N_HOOKS = (int)(sizeof H / sizeof H[0]);
static const char *volatile g_last = "-";

typedef uint64_t (*GenFn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
// One generic hook per table entry: 6 integer args forwarded unchanged, x0 returned. Only BHV_TriggerScreenLaunch may change an arg.
template <int I> static uint64_t hk(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
  Hook &h = H[I];
  g_last = h.name;
  cfg_poll();
  uint64_t nb = b;
  if (I == H_LAUNCH && g_force >= 0) nb = (uint64_t)g_force;
  if (h.logged < 300) {
    h.logged++;
    if (nb != b) logf_("%s(actor 0x%llx, action %llu -> forced %llu)", h.name, (unsigned long long)a, (unsigned long long)(b & 0xffffffffu), (unsigned long long)nb);
    else         logf_("%s(0x%llx, 0x%llx, 0x%llx, 0x%llx)", h.name, (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, (unsigned long long)d);
  }
  return h.orig ? ((GenFn)h.orig)(a, nb, c, d, e, f) : 0;
}
template <size_t... Is> static void *hook_ptr(int i, std::index_sequence<Is...>) {
  static void *tbl[] = {(void *)&hk<(int)Is>...};
  return tbl[i];
}
static_assert(sizeof(H) / sizeof(H[0]) == 20, "hook_for() builds 20 hook bodies: keep it equal to the table size");
static void *hook_for(int i) { return hook_ptr(i, std::make_index_sequence<20>{}); }

// ---------------------------------------------------------------- GOT patching
struct DlCtx { const char *name; uintptr_t base; const ElfW(Phdr) *phdr; int phnum; };
static int dl_cb(struct dl_phdr_info *info, size_t, void *data) {
  DlCtx *c = (DlCtx *)data;
  if (info->dlpi_name && strstr(info->dlpi_name, c->name)) { c->base = info->dlpi_addr; c->phdr = info->dlpi_phdr; c->phnum = info->dlpi_phnum; return 1; }
  return 0;
}
static int patch_got(const char *lib, const char *sym, void *hook, void **origOut) {
  DlCtx c = {lib, 0, nullptr, 0};
  if (!dl_iterate_phdr(dl_cb, &c)) return 0;
  const ElfW(Dyn) *dyn = nullptr;
  for (int i = 0; i < c.phnum; i++) if (c.phdr[i].p_type == PT_DYNAMIC) dyn = (const ElfW(Dyn) *)(c.base + c.phdr[i].p_vaddr);
  if (!dyn) return 0;
  auto fix = [&](uintptr_t p) { return p >= c.base ? p : c.base + p; };
  uintptr_t jmprel = 0, rela = 0, symtab = 0, strtab = 0; size_t jmpsz = 0, relasz = 0;
  for (const ElfW(Dyn) *d = dyn; d->d_tag != DT_NULL; d++) {
    switch (d->d_tag) {
      case DT_JMPREL: jmprel = fix(d->d_un.d_ptr); break;
      case DT_PLTRELSZ: jmpsz = d->d_un.d_val; break;
      case DT_RELA: rela = fix(d->d_un.d_ptr); break;
      case DT_RELASZ: relasz = d->d_un.d_val; break;
      case DT_SYMTAB: symtab = fix(d->d_un.d_ptr); break;
      case DT_STRTAB: strtab = fix(d->d_un.d_ptr); break;
    }
  }
  if (!symtab || !strtab) return 0;
  const long pg = sysconf(_SC_PAGESIZE);
  int patched = 0;
  struct Tbl { uintptr_t p; size_t sz; } tbls[2] = {{jmprel, jmpsz}, {rela, relasz}};
  for (auto &t : tbls) {
    if (!t.p) continue;
    const ElfW(Rela) *r = (const ElfW(Rela) *)t.p;
    for (size_t i = 0; i < t.sz / sizeof(ElfW(Rela)); i++) {
      const unsigned type = (unsigned)(r[i].r_info & 0xffffffffu), si = (unsigned)(r[i].r_info >> 32);
      if (type != 1026 && type != 1025) continue;                     // JUMP_SLOT, GLOB_DAT
      const ElfW(Sym) *sy = &((const ElfW(Sym) *)symtab)[si];
      if (strcmp((const char *)strtab + sy->st_name, sym) != 0) continue;
      void **slot = (void **)(c.base + r[i].r_offset);
      if (*slot == hook || !*slot) continue;
      if (mprotect((void *)((uintptr_t)slot & ~(uintptr_t)(pg - 1)), pg, PROT_READ | PROT_WRITE) != 0) continue;
      if (!*origOut) *origOut = *slot;
      __atomic_store_n(slot, hook, __ATOMIC_RELEASE);
      patched++;
    }
  }
  return patched;
}

// ---------------------------------------------------------------- crash line (then hand the signal back)
static struct sigaction g_oldSeg, g_oldBus, g_oldAbrt;
static void on_crash(int sig, siginfo_t *si, void *uc) {
  char b[200];
  snprintf(b, sizeof b, "CRASH signal %d addr %p | last traced call: %s", sig, si ? si->si_addr : nullptr, g_last);
  FILE *f = fopen(g_logPath, "a"); if (f) { fprintf(f, "[%8.3f] %s\n", now_s(), b); fclose(f); }
  struct sigaction *o = sig == SIGSEGV ? &g_oldSeg : sig == SIGBUS ? &g_oldBus : &g_oldAbrt;
  sigaction(sig, o, nullptr);
  if (o->sa_flags & SA_SIGINFO) { if (o->sa_sigaction) o->sa_sigaction(sig, si, uc); }
  else if (o->sa_handler && o->sa_handler != SIG_IGN && o->sa_handler != SIG_DFL) o->sa_handler(sig);
  else raise(sig);
}
static void install_crash() {
  struct sigaction sa; memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = on_crash; sa.sa_flags = SA_SIGINFO | SA_RESETHAND; sigemptyset(&sa.sa_mask);
  sigaction(SIGSEGV, &sa, &g_oldSeg); sigaction(SIGBUS, &sa, &g_oldBus); sigaction(SIGABRT, &sa, &g_oldAbrt);
}

// ---------------------------------------------------------------- installer
static void *installer(void *) {
  const char *lib = GAME_LIB_DEFAULT;
  for (int i = 0; i < 6000; i++) {
    DlCtx p = {lib, 0, nullptr, 0};
    if (dl_iterate_phdr(dl_cb, &p)) break;
    usleep(20000);
    if (i == 5999) { logf_("game lib %s not found - nothing hooked", lib); return nullptr; }
  }
  usleep(800000);
  int total = 0, missing = 0;
  for (int i = 0; i < N_HOOKS; i++) {
    const int n = patch_got(lib, H[i].sym, hook_for(i), &H[i].orig);
    if (n > 0) total += n; else { missing++; logf_("not hooked: %s", H[i].name); }
  }
  logf_("ready: %d import slots patched, %d functions without a slot", total, missing);
  return nullptr;
}

__attribute__((constructor)) static void screenfx_init() {
  init_paths();
  logf_("screenfx v0.1 (trace + force test) | package %s", g_pkg[0] ? g_pkg : "?");
  install_crash();
  pthread_t th; pthread_create(&th, nullptr, installer, nullptr); pthread_detach(th);
}
