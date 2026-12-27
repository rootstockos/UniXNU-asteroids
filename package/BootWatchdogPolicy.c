// SPDX-License-Identifier: MIT
// From Allenwdk/UniXNU-uke package/BootWatchdogPolicy.c. asteroids also runs under Gunyah, so the watchdog pet thread
// applies here as well. asteroids additions (only with sheng-gpu-addon=1): sheng-lite keeps the bluetoothd job for the GPU addon's
// daemon (T16b), an exec log for the GPU probe's diagnostics (T16b), and bluetoothd's exec turned into the daemon (T16c,
// with sheng-gpu-addon-swap=1).
// Explicit temporary bring-up policy for an unavailable watchdog backend.
// Runs after writable scratch Data mounts, before the unchanged launchd exec.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sysproto.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <sys/kauth.h>

static const char policy_head[] =
 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
 "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
 "<plist version=\"1.0\"><dict>";
static const char policy_watchdogd[]="<key>com.apple.watchdogd</key><true/><key>com.apple.watchdog</key><true/>";
// Bring-up isolation: hardware stacks show identityservicesd, contextstored and locationd in a
// cycle of synchronous XPC waits. A disabled job makes its Mach service lookups fail instead of hang.
// sheng-disable-jobs=<label>[,<label>...] (restricted label characters, bounded length).
static const char policy_tail[]="</dict></plist>\n";
// sheng-lite=1: jobs that only reach for the network, iCloud or the photo library and have nothing to do on this tablet (no radios, no accounts),
// all of which start at the first boot of a fresh Data and compete with SpringBoard for the CPU and for memory. The first two were
// part of a cycle of synchronous XPC waits the isolation work found. Labels are the ones in the target's own LaunchDaemons.
// CommCenter was the third of that cycle and is no longer left out: without a /baseband node launchd takes the job that iOS has for devices
// without a modem (same label). While it is missing, SpringBoard connects again 1 s after every refusal, without end: about 8 ms on its main
// thread each time, and the idle timer starts again. UniXNU-uke starts it, too (2656b1355). disable-jobs=com.apple.CommCenter leaves it out.
static const char lite_jobs[]=
 "com.apple.identityservicesd,com.apple.locationd,com.apple.bluetoothd,"
 "com.apple.photoanalysisd,com.apple.mediaanalysisd,com.apple.mediastream.mstreamd,com.apple.icloud.searchpartyd,"
 "com.apple.findmy.findmybeaconingd,com.apple.familycircled,com.apple.financed,com.apple.softwareupdateservicesd,"
 "com.apple.ndoagent,com.apple.biomesyncd,com.apple.email.maild,com.apple.amsengagementd,com.apple.adid,com.apple.eyereliefd,"
 // Crash or respawn loops seen on hardware (int-176): fairplayd.A2 is KeepAlive and exits at once (22 launches in 6 minutes), passd crashes,
 // obliteration is a data-wipe daemon with nothing to do here. iconservicesagent also dies in CI::GLContext::init, but disabling it leaves
 // the icons missing (seen on hardware), so it stays enabled. From UniXNU-sheng (d4c299b, 25a0eaa): coreduetd keeps one thread above 50 % of a
 // core for the whole boot (here d1 read 100 % busy at its top clock on an idle desktop in every log since the Wi-Fi boots); the advice and
 // statistics services have nothing to advise on here (sheng: PerfPowerServices held 1.8 of 7 CPUs while it wrote its power database).
 "com.apple.fairplayd.A2,com.apple.passd,com.apple.mobile.obliteration,com.apple.coreduetd,"
 "com.apple.PerfPowerServices,com.apple.PerfPowerServicesExtended,com.apple.perfpowermetricd,com.apple.siriinferenced,"
 // siriactionsd stays enabled: it vends com.apple.siri.VoiceShortcuts.xpc, without which WidgetKit's ControlAction cannot make a
 // CHSIntentReference and fatalErrors, so CalculatorWidget, WorldClockWidget and LauncherControlExtension crashed at every boot.
 "com.apple.siriknowledged,com.apple.duetexpertd,com.apple.modelcatalogd,"
 // iOS 27 (iPhone17,4), merged1: KeepAlive daemons that exit(0) within seconds, so launchd respawns each every 10 s all boot (about
 // 30 launches apiece): fairplayd.H2 is the iPhone's fairplayd.A2, fskitd cannot hand its mach port to the kernel (no FSKit there),
 // aonsensed asks Wi-Fi for its interface and exits.
 "com.apple.fairplayd.H2,com.apple.filesystems.fskitd,com.apple.aonsensed,"
 // lskdd, the helper for protected video, ends again within a second. From about six minutes after the start, when daily work becomes due,
 // launchd runs it again every 1.04 s for as long as the phone is on (1158 starts in 20 minutes); its job has ThrottleInterval 0.
 "com.apple.lskdd,"
 // spotlightknowledged.updater, which prepares documents for Spotlight, crashed in every start seen. It wants its folder's protection class (C)
 // on a new file in it; owner-dataprotect keeps the class of the folder but gives the new file D, so it deletes the folder and stops itself.
 "com.apple.spotlightknowledged.updater";
static char policy[4096],jobs[200];
volatile int sheng_watchdog_policy_status=-1;

// iPadOS 27 (xnu-12377): the boot arguments this board always sets, built into the kernel as sheng's (UniXNU-sheng
// BootWatchdogPolicy.c), so the command line carries only what changes between boots. sheng's bring-up patch reads them after the
// command line (pexpert/gen/bootargs.c PE_builtin_boot_args); a name on the command line wins. iPadOS 17 has no reader and ignores them.
// - owner-staged-apps=1: the deletable system apps (Notes, Weather, ...) shown as a union view over /Applications; the owner Data seed
//   marks the first-boot migration done, so nothing installs them and only Settings was on the home screen.
// - owner-dataprotect=1: the unencrypted Data volume keeps the protection class a caller sets; PosterBoard found its store's class
//   missing, judged it not viable and showed no wallpaper.
// - disable-jobs=com.apple.cameracaptured: the camera capture daemon, which is of use only with camera=6. iOS 27's profile in board.toml sets
//   that and disable-jobs=com.apple.none in place of this.
// - sched_preemption_disable_debug_mode=0 interrupt-masked-debug-mode=0 validation_disables=0x311ec: the DEVELOPMENT kernel's
//   preemption-disabled and interrupt-masked timing checks (their iPhone limits are 24 MHz tick counts: 625 us and 6.25 ms on this
//   19.2 MHz timer; the GPU and display paths exceed them) and madvise's free-page zero filling, off as on a release kernel. Also
//   off, as on a release kernel: a backtrace stored for every process reference (0x20000), a walk of the page's whole mapping list on
//   every unmap (0x4; a shared cache page is mapped by every process), the register access trace (0x100), compressor checksums (0x20),
//   0x80 and 0x8. Assertions (0x800) stay on: that bit flips static_if sites, which the POST seal does not model.
char PE_builtin_boot_args[]="owner-staged-apps=1 owner-dataprotect=1 disable-jobs=com.apple.cameracaptured sched_preemption_disable_debug_mode=0 interrupt-masked-debug-mode=0 validation_disables=0x311ec";
// asteroids T16b: with the GPU addon (sheng-gpu-addon=1) its test daemon takes the bluetoothd job name (UniXNU's
// build-adreno-metal-plugin.py: that job is RunAtLoad and was seen to run on every boot), so sheng-lite leaves that one label enabled.
static const char lite_kept_for_addon[]="com.apple.bluetoothd";

// asteroids T16b: an exec log for the boot diagnostics (the GPU probe prints it). A KAUTH_SCOPE_FILEOP listener sees every exec with
// its path: a count of all execs, the last eight names, and counts for the names the GPU addon's daemon may run under. Plain counters
// written without a lock: a lost update only blurs a diagnostic. Registered before launchd starts; never removed.
volatile uint32_t asteroids_exec_total,asteroids_exec_ngpu,asteroids_exec_bluetoothd,asteroids_exec_fdr,asteroids_exec_seq;
char asteroids_exec_last[8][24];
char asteroids_exec_ngpu_path[64];
volatile int32_t asteroids_exec_ngpu_uid=-1;   // T16c: the user the daemon runs as (bluetoothd's job decides)
static int asteroids_exec_listener(kauth_cred_t credential,void *data,kauth_action_t action,uintptr_t arg0,uintptr_t arg1,uintptr_t arg2,uintptr_t arg3) {
 (void)data;(void)arg0;(void)arg2;(void)arg3;
 const char *path=(const char *)arg1;
 if(action!=KAUTH_FILEOP_EXEC || !path)return KAUTH_RESULT_DEFER;
 const char *name=strrchr(path,'/');name=name?name+1:path;
 const uint32_t n=asteroids_exec_total;asteroids_exec_total=n+1;
 strlcpy(asteroids_exec_last[n&7],name,sizeof(asteroids_exec_last[0]));
 if(!strncmp(path,"/private/var/ngpu/",18)){asteroids_exec_ngpu=asteroids_exec_ngpu+1;strlcpy(asteroids_exec_ngpu_path,path,sizeof(asteroids_exec_ngpu_path));asteroids_exec_ngpu_uid=credential?(int32_t)kauth_cred_getuid(credential):-2;}
 if(!strcmp(name,"bluetoothd"))asteroids_exec_bluetoothd=asteroids_exec_bluetoothd+1;
 for(const char *c=name;*c;++c)if(!strncmp(c,"fdr_loader",10)){asteroids_exec_fdr=asteroids_exec_fdr+1;break;}
 asteroids_exec_seq=asteroids_exec_seq+1;
 return KAUTH_RESULT_DEFER;
}
static void asteroids_exec_log_start(void) {
 static kauth_listener_t listener;
 if(!listener)listener=kauth_listen_scope(KAUTH_SCOPE_FILEOP,asteroids_exec_listener,NULL);
}

// asteroids T16c: launchd starts its jobs from its own compiled list, so the addon's job plists never ran (T16b: the real bluetoothd ran,
// ngpu 0). Instead the kernel's exec hook (UniXNU zzy-native-gpu-addon-mount.patch) runs the GPU test daemon in place of bluetoothd, which
// this board does not use: launchd's own com.apple.bluetoothd job, only the program changes. Same idea as pandora's sweetexecswap.
extern const char *(*native_gpu_addon_exec_substitute)(const char *path);
/* iOS 27 (xnu-12377): the exec substitute hook and the loader-memory release are defined by iPadOS 17's xnu-10063 patches
 * (zzy-native-gpu-addon-mount.patch, zzyj-board-mfree-prepare-stub.patch) only. Weak definitions keep the arm64e link whole;
 * a kernel that has the real ones keeps them. Without the hook the policy's substitute is set but never called. */
/* Board stand-ins: weak on arm64 (iPadOS 17), where a real definition may be linked beside them; strong on arm64e (iOS 27),
 * whose chained-fixup kernel keeps every weak definition as a by-name import that the prelinker cannot bind. */
#ifndef BOARD_STANDIN
#if defined(__arm64e__)
#define BOARD_STANDIN
#else
#define BOARD_STANDIN __attribute__((weak))
#endif
#endif
BOARD_STANDIN const char *(*native_gpu_addon_exec_substitute)(const char *path) = 0;
BOARD_STANDIN bool ml_static_mfree_prepare(unsigned long vaddr, unsigned long size) {(void)vaddr; (void)size; return false;}
volatile uint32_t asteroids_exec_swaps;
static const char *asteroids_exec_substitute(const char *path) {
 if(!path || strcmp(path,"/usr/sbin/bluetoothd"))return NULL;
 const uint32_t n=asteroids_exec_swaps;asteroids_exec_swaps=n+1;
 if(n<4)printf("ASTEROIDS GPU: exec swap %u: /usr/sbin/bluetoothd -> /private/var/ngpu/bin/asteroidsgpud\n",n+1);
 return "/private/var/ngpu/bin/asteroidsgpud";
}

// sheng-setup=1 or sheng-data-reset=2 (the install entry's "show Hello" choice): remove Setup's completion flags once, so this boot shows the Hello page.
// iPadOS writes them again when Setup finishes, so later boots do not show it. Absent files are fine.
static int sheng_boot_setup_reset(proc_t p,uint64_t scratch) {
 static const char *const files[]={
  "/private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist",
  "/private/var/mobile/Library/Preferences/com.apple.purplebuddy.notbackedup.plist"};
 for(unsigned i=0;i<sizeof(files)/sizeof(files[0]);++i) {
  int32_t result=0;
  int error=copyout(files[i],scratch,strlen(files[i])+1);
  if(error)return error;
  struct unlink_args rm={.path=scratch};
  error=unlink(p,&rm,&result);
  if(error && error!=ENOENT)return error;
 }
 return 0;
}

// One comma-separated label at *c into the policy as a disabled key; advances *c past it.
static int append_job(const char **cursor,const char *skip) {
 const char *c=*cursor,*e=c;while(*e && *e!=',')++e;
 if(e>c && !(skip && strlen(skip)==(size_t)(e-c) && !memcmp(skip,c,(size_t)(e-c)))) {
  if(strlcat(policy,"<key>",sizeof(policy))>=sizeof(policy))return EINVAL;
  size_t at=strlen(policy);if(at+(size_t)(e-c)+1>=sizeof(policy))return EINVAL;
  memcpy(policy+at,c,(size_t)(e-c));policy[at+(size_t)(e-c)]=0;
  if(strlcat(policy,"</key><true/>",sizeof(policy))>=sizeof(policy))return EINVAL;
 }
 *cursor=*e?e+1:e;return 0;
}

// The boot-log archive compiles against the exported headers only; the
// scheduler entry point and priority below are private osfmk declarations.
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation,
                                                  void *parameter, int priority,
                                                  thread_t *new_thread);
#define BASEPRI_PREEMPT 92

// The device repository's one SMC: x0-x7 in r[], and back in r[] after the call. The SMC Calling Convention lets the
// callee change x4-x17. The Gunyah watchdog pet below and the GPU probe's secure monitor calls (mode 15) share it.
void sheng_smc_call(uint64_t r[8]);
void sheng_smc_call(uint64_t r[8]) {
 register uint64_t x0 __asm("x0")=r[0];
 register uint64_t x1 __asm("x1")=r[1];
 register uint64_t x2 __asm("x2")=r[2];
 register uint64_t x3 __asm("x3")=r[3];
 register uint64_t x4 __asm("x4")=r[4];
 register uint64_t x5 __asm("x5")=r[5];
 register uint64_t x6 __asm("x6")=r[6];
 register uint64_t x7 __asm("x7")=r[7];
 __asm__ volatile("smc #0" : "+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3),"+r"(x4),"+r"(x5),"+r"(x6),"+r"(x7) : :
                  "x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","memory");
 r[0]=x0;r[1]=x1;r[2]=x2;r[3]=x3;r[4]=x4;r[5]=x5;r[6]=x6;r[7]=x7;
}

// The device runs under Gunyah and the hypervisor keeps a virtual watchdog for
// this VM. Android's gh_virt_wdt pets it from a timer; the UEFI pet only covers
// the firmware handoff, and the CPU display renderer can take minutes, so keep
// petting it from a kernel thread even when boot-progress is compiled out.
// asteroids: until BootReset.c arms the watchdog. From then on its thread alone pings, because it stops at a panic; this one does not look
// for a panic, and its pings from another core kept a phone that had panicked from being restarted.
extern int boot_reset_watchdog_taken(void) __attribute__((weak_import));
static void uke_gunyah_wdt_pet_thread(void *arg, wait_result_t result) {
 (void)arg;(void)result;
 for (;;) {
  if(!&boot_reset_watchdog_taken || !boot_reset_watchdog_taken()) {
   uint64_t r[8]={0x86000007,0,0,0,0,0,0,0};
   sheng_smc_call(r);
  }
  assert_wait_timeout((event_t)&uke_gunyah_wdt_pet_thread,THREAD_UNINT,5000,NSEC_PER_MSEC);
  thread_block(THREAD_CONTINUE_NULL);
 }
}
static int uke_gunyah_wdt_started;
static void uke_gunyah_wdt_start(void) {
 thread_t thread;
 if(uke_gunyah_wdt_started)return;
 uke_gunyah_wdt_started=1;
 if(kernel_thread_start_priority(uke_gunyah_wdt_pet_thread,0,BASEPRI_PREEMPT,&thread)==KERN_SUCCESS)thread_deallocate(thread);
 else printf("sheng bring-up Gunyah watchdog pet thread failed\n");
}

int sheng_boot_watchdog_policy(void *process, uint64_t scratch) {
 proc_t p=process;
 int enabled=0,error=0,fd=-1;int32_t result=0;
 uke_gunyah_wdt_start();
 int addon=0;PE_parse_boot_argn("gpu-addon",&addon,sizeof(addon));
 // The swap only when the addon carries the daemon (sheng-gpu-addon-swap=1, T16c); T17's addon brings the Metal plugin instead.
 int swap=0;PE_parse_boot_argn("gpu-addon-swap",&swap,sizeof(swap));
 if(addon==1){asteroids_exec_log_start();if(swap==1)native_gpu_addon_exec_substitute=asteroids_exec_substitute;}
 // asteroids T33: on by default (as uke boots); sheng-disable-watchdogd=0 keeps watchdogd.
 enabled=1;PE_parse_boot_argn("disable-watchdogd",&enabled,sizeof(enabled));
 if(!PE_parse_boot_argn("disable-jobs",jobs,sizeof(jobs)))jobs[0]=0;jobs[sizeof(jobs)-1]=0;
 int lite=0;PE_parse_boot_argn("lite",&lite,sizeof(lite));if(lite!=1)lite=0;
 if(enabled!=1)enabled=0;
 for(const char *c=jobs;*c;++c)if(!((*c>='a'&&*c<='z')||(*c>='A'&&*c<='Z')||(*c>='0'&&*c<='9')||*c=='.'||*c=='-'||*c==','))return EINVAL;
 int setup=0,reset=0;
 PE_parse_boot_argn("setup",&setup,sizeof(setup));
 PE_parse_boot_argn("data-reset",&reset,sizeof(reset));   // 2 = erase Data and show the Hello page; 1 = erase Data, Setup stays skipped
 if(reset==2)setup=1;
 if(setup==1 && (error=sheng_boot_setup_reset(p,scratch))) {
  sheng_watchdog_policy_status=error;
  printf("sheng setup flags reset failed: %d\n",error);
  return error;
 }
 if(setup==1)printf("sheng setup flags reset: Hello page on this boot\n");
 if(!enabled && !jobs[0] && !lite)return 0;
 policy[0]=0;strlcat(policy,policy_head,sizeof(policy));
 if(enabled)strlcat(policy,policy_watchdogd,sizeof(policy));
 // lite-keep=<label>[,<label>...]: labels of the lite list that stay enabled on this boot (a test of one job without a new kernel).
 static char lite_keep[256];
 if(!PE_parse_boot_argn("lite-keep",lite_keep,sizeof(lite_keep)))lite_keep[0]=0;lite_keep[sizeof(lite_keep)-1]=0;
 if(lite)for(const char *c=lite_jobs;*c;) {
  const char *e=c;while(*e && *e!=',')++e;
  int kept=0;
  for(const char *k=lite_keep;*k && !kept;) {
   const char *ke=k;while(*ke && *ke!=',')++ke;
   kept=(ke-k)==(e-c) && !memcmp(k,c,(size_t)(e-c));
   k=*ke?ke+1:ke;
  }
  if(kept){c=*e?e+1:e;continue;}
  if((error=append_job(&c,addon==1?lite_kept_for_addon:NULL)))return error;
 }
 for(const char *c=jobs;*c;) {if((error=append_job(&c,NULL)))return error;}
 strlcat(policy,policy_tail,sizeof(policy));
 const char *directory="/private/var/db/com.apple.xpc.launchd";
 const char *path="/private/var/db/com.apple.xpc.launchd/disabled.plist";
 if((error=copyout(directory,scratch,strlen(directory)+1)))goto done;
 struct mkdir_args md={.path=scratch,.mode=0755};
 error=mkdir(p,&md,&result);
 if(error && error!=EEXIST)goto done;
 if((error=copyout(path,scratch,strlen(path)+1)))goto done;
 // With persistent Data the previous boot's file is there: this policy is rewritten in place on every boot (it must follow the
 // boot arguments). Symlinks are still refused (O_NOFOLLOW) and the fstat check below insists on a root-owned regular file.
 struct open_args op={.path=scratch,.flags=O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW,.mode=0644};
 if((error=open(p,&op,&result)))goto done;
 fd=result;
 // The scratch page keeps the cache-mount environment slots at +0x400, so the policy (the lite list makes it longer than 0x200 bytes) goes
 // out in pieces through the 0x200 bytes at +0x200.
 for(size_t sent=0,total=strlen(policy);sent<total;) {
  size_t piece=total-sent<0x1f0?total-sent:0x1f0;
  if((error=copyout(policy+sent,scratch+0x200,piece)))goto done;
  struct write_args wr={.fd=fd,.cbuf=scratch+0x200,.nbyte=piece};
  user_ssize_t written=0;
  if((error=write(p,&wr,&written)))goto done;
  if(written!=(user_ssize_t)piece){error=EIO;goto done;}
  sent+=piece;
 }
 struct fchown_args owner={.fd=fd,.uid=0,.gid=0};
 if((error=fchown(p,&owner,&result)))goto done;
 struct fchmod_args mode={.fd=fd,.mode=0644};
 if((error=fchmod(p,&mode,&result)))goto done;
 struct fsync_args sync={.fd=fd};
 if((error=fsync(p,&sync,&result)))goto done;
 // Preserve the cache-mount environment slots at +0x400, +0x500, +0x600.
 struct fstat64_args sa={.fd=fd,.ub=scratch+0x800};struct stat64 st={0};
 if((error=sys_fstat64(p,&sa,&result)) || (error=copyin(sa.ub,&st,sizeof(st))))goto done;
 if(st.st_uid!=0 || st.st_gid!=0 || !S_ISREG(st.st_mode) || (st.st_mode&0777)!=0644 || st.st_size!=(off_t)(strlen(policy)))error=EINVAL;
 done:
 if(fd>=0){struct close_args cl={.fd=fd};int e=sys_close(p,&cl,&result);if(!error)error=e;}
 // A real empty migration marker selects the qualified modern override loader.
 if(!error) {
  const char *marker="/private/var/db/com.apple.xpc.launchd/disabled.migrated";
  error=copyout(marker,scratch,strlen(marker)+1);
  if(!error) {
   struct open_args mark={.path=scratch,.flags=O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,.mode=0644};
   error=open(p,&mark,&result);
   if(!error){struct close_args cl={.fd=result};error=sys_close(p,&cl,&result);}
   else if(error==EEXIST)error=0;
  }
 }
 sheng_watchdog_policy_status=error;
 printf("sheng bring-up watchdogd launch policy: %d (hardware watchdog not implemented)\n",error);
 return error;
}
