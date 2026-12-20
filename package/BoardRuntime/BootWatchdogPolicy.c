// SPDX-License-Identifier: MIT
// Derived from UniXNU-sheng/package/BootWatchdogPolicy.c.
// development-only watchdogd & lite job isolation; no hardware watchdog support implied.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sysproto.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <pexpert/pexpert.h>
volatile int cheeseburger_watchdog_policy_status=-1;
volatile int cheeseburger_watchdog_policy_requested;
volatile int cheeseburger_watchdog_policy_applied;
#include "BootUserlandPolicy.h"
#include "BoardBootArgs.h"
volatile int cheeseburger_upstream_policy_requested,cheeseburger_upstream_policy_applied;
volatile int cheeseburger_upstream_policy_status=-1;

static const char cb_policy_head[]=
 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
 "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
 "<plist version=\"1.0\"><dict>";
static const char cb_policy_tail[]="</dict></plist>\n";
// Aligned with UniXNU-sheng lite_jobs plus com.apple.watchdogd and com.apple.searchd
// (which was seen in a 95x crash/corpse respawn loop on cheeseburger iOS 16).
static const char cb_lite_jobs[]=
 "com.apple.watchdogd,com.apple.identityservicesd,com.apple.locationd,com.apple.CommCenter,"
 "com.apple.searchd,com.apple.photoanalysisd,com.apple.mediaanalysisd,com.apple.mediastream.mstreamd,"
 "com.apple.icloud.searchpartyd,com.apple.findmy.findmybeaconingd,com.apple.familycircled,com.apple.financed,"
 "com.apple.softwareupdateservicesd,com.apple.ndoagent,com.apple.biomesyncd,com.apple.email.maild,"
 "com.apple.amsengagementd,com.apple.adid,com.apple.eyereliefd,com.apple.fairplayd.A2,com.apple.passd,"
 "com.apple.mobile.obliteration,com.apple.coreduetd,com.apple.PerfPowerServices,"
 "com.apple.PerfPowerServicesExtended,com.apple.perfpowermetricd,com.apple.siriinferenced,"
 "com.apple.siriknowledged,com.apple.siriactionsd,com.apple.duetexpertd,com.apple.modelcatalogd,"
 "com.apple.mediaserverd,com.apple.BTServer,com.apple.bluetoothd,"
 "com.apple.driverkitd,com.apple.vmd,com.apple.corevm.vmd,com.apple.voicemail.vmd,"
 "com.apple.fairplayd.H2,com.apple.WirelessRadioManager,com.apple.WirelessRadioManagerd,"
 "com.apple.contextstored,com.apple.aggregated,"
 "com.apple.healthd,com.apple.findmydeviced,com.apple.icloud.findmydeviced,"
 "com.apple.rtcreportingd,com.apple.ap.promotedcontentd,com.apple.fitcored,"
 "com.apple.SeymourServices.fitcored,com.apple.fitness.fitcored,"
 "com.apple.adprivacyd,com.apple.ap.adprivacyd,com.apple.adtrackingd,"
 "com.apple.geod,com.apple.backupd,com.apple.suggestd,"
 "com.apple.metrickitd,com.apple.remotemanagementd,com.apple.betaenrollmentd,"
 "com.apple.powerdatad,com.apple.fitnesscoachingd,com.apple.healthappd,"
 "com.apple.NanoUniverse.AegirProxyApp.AegirPoster,com.apple.NanoUniverse.AegirProxyApp";
static char cb_policy_buf[4096];

static int cb_append_job(const char **cursor) {
 const char *c=*cursor,*e=c;while(*e && *e!=',')++e;
 if(e>c) {
  if(strlcat(cb_policy_buf,"<key>",sizeof(cb_policy_buf))>=sizeof(cb_policy_buf))return EINVAL;
  size_t at=strlen(cb_policy_buf);if(at+(size_t)(e-c)+1>=sizeof(cb_policy_buf))return EINVAL;
  memcpy(cb_policy_buf+at,c,(size_t)(e-c));cb_policy_buf[at+(size_t)(e-c)]=0;
  if(strlcat(cb_policy_buf,"</key><true/>",sizeof(cb_policy_buf))>=sizeof(cb_policy_buf))return EINVAL;
 }
 *cursor=*e?e+1:e;return 0;
}

int cheeseburger_boot_watchdog_policy(void *process, uint64_t scratch) {
 cheeseburger_watchdog_policy_status=0;
#if DEVELOPMENT || DEBUG
 proc_t p=process;int enabled=0,upstream=0,lite=0,error=0,fd=-1;int32_t result=0;
 cb_board_arg("cheeseburger-disable-watchdogd",&enabled,sizeof(enabled));
 cb_board_arg("cheeseburger-upstream-userland",&upstream,sizeof(upstream));
 PE_parse_boot_argn("lite",&lite,sizeof(lite));
 if(lite!=1 && lite!=2)lite=0;
 unsigned mask=cheeseburger_policy_mask(enabled,upstream);
 if(!mask && !lite)return 0;
 const char *policy=NULL;
 if(lite) {
  cb_policy_buf[0]=0;
  strlcat(cb_policy_buf,cb_policy_head,sizeof(cb_policy_buf));
  for(const char *c=cb_lite_jobs;*c;) { if((error=cb_append_job(&c)))goto done; }
  if(strlcat(cb_policy_buf,cb_policy_tail,sizeof(cb_policy_buf))>=sizeof(cb_policy_buf)){error=EINVAL;goto done;}
  policy=cb_policy_buf;
  mask|=0x10u;
 } else {
  policy=(mask==7)?cheeseburger_upstream_xml:cheeseburger_watchdog_xml;
 }
 size_t policy_bytes=strlen(policy);
 cheeseburger_upstream_policy_requested=(mask==7);
 cheeseburger_watchdog_policy_requested=1;
 const char *directory="/private/var/db/com.apple.xpc.launchd";
 const char *path="/private/var/db/com.apple.xpc.launchd/disabled.plist";
 if((error=copyout(directory,scratch,strlen(directory)+1)))goto done;
 struct mkdir_args md={.path=scratch,.mode=0755};error=mkdir(p,&md,&result);
 if(error && error!=EEXIST)goto done;
 if((error=copyout(path,scratch,strlen(path)+1)))goto done;
 // With persistent Data and lite=1, rewrite disabled.plist in place so boot-arg policy always applies.
 int open_flags=lite?(O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW):(O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW);
 struct open_args op={.path=scratch,.flags=open_flags,.mode=0644};
 if((error=open(p,&op,&result)))goto done;fd=result;
 // Write in <=0x1f0-byte chunks through scratch+0x200 to preserve cache-mount slots at +0x400/+0x500/+0x600.
 for(size_t sent=0;sent<policy_bytes;) {
  size_t piece=policy_bytes-sent<0x1f0?policy_bytes-sent:0x1f0;
  if((error=copyout(policy+sent,scratch+0x200,piece)))goto done;
  struct write_args wr={.fd=fd,.cbuf=scratch+0x200,.nbyte=piece};user_ssize_t written=0;
  if((error=write(p,&wr,&written)))goto done;
  if(written!=(user_ssize_t)piece){error=EIO;goto done;}
  sent+=piece;
 }
 struct fchown_args owner={.fd=fd,.uid=0,.gid=0};if((error=fchown(p,&owner,&result)))goto done;
 struct fchmod_args mode={.fd=fd,.mode=0644};if((error=fchmod(p,&mode,&result)))goto done;
 struct fsync_args sync={.fd=fd};if((error=fsync(p,&sync,&result)))goto done;
 struct fstat64_args sa={.fd=fd,.ub=scratch+0x800};struct stat64 st={0};
 if((error=sys_fstat64(p,&sa,&result)) || (error=copyin(sa.ub,&st,sizeof(st))))goto done;
 if(st.st_uid!=0 || st.st_gid!=0 || !S_ISREG(st.st_mode) || (st.st_mode&07777)!=0644 || st.st_size!=(off_t)(policy_bytes)){error=EINVAL;goto done;}
 {struct close_args cl={.fd=fd};error=sys_close(p,&cl,&result);fd=-1;if(error)goto done;}
 const char *marker="/private/var/db/com.apple.xpc.launchd/disabled.migrated";
 if((error=copyout(marker,scratch,strlen(marker)+1)))goto done;
 struct open_args mark={.path=scratch,.flags=O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,.mode=0644};
 error=open(p,&mark,&result);
 if(!error) {
  fd=result;
  owner.fd=fd;mode.fd=fd;sync.fd=fd;sa.fd=fd;
  if((error=fchown(p,&owner,&result)) || (error=fchmod(p,&mode,&result)) || (error=fsync(p,&sync,&result)))goto done;
  if((error=sys_fstat64(p,&sa,&result)) || (error=copyin(sa.ub,&st,sizeof(st))))goto done;
  if(st.st_uid!=0 || st.st_gid!=0 || !S_ISREG(st.st_mode) || (st.st_mode&07777)!=0644 || st.st_size!=0)error=EINVAL;
 } else if(error==EEXIST) {
  error=0;
 }
 done:
 if(fd>=0){struct close_args cl={.fd=fd};int e=sys_close(p,&cl,&result);if(!error)error=e;}
 cheeseburger_watchdog_policy_status=error;
 if(!error)cheeseburger_watchdog_policy_applied=1;
 if(cheeseburger_upstream_policy_requested){cheeseburger_upstream_policy_status=error;cheeseburger_upstream_policy_applied=!error;}
 printf("P21-UP1 launch policy mask=%u lite=%d bytes=%zu status=%d\n",mask,lite,policy_bytes,error);
 printf("cheeseburger development-only watchdogd job isolation: %d (hardware watchdog unsupported)\n",error);
 return error;
#else
 (void)process;(void)scratch;return 0;
#endif
}
