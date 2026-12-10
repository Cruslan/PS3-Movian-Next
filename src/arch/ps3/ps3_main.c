/*
 *  Copyright (C) 2007-2015 Lonelycoder AB
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 *  This program is also available under a commercial proprietary license.
 *  For more information, contact andreas@lonelycoder.com
 */
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/param.h>

#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <malloc.h>
#include <dirent.h>
#include <assert.h>
#include <fcntl.h>


#include <netinet/in.h>
#include <net/net.h>
#include <net/netctl.h>


#include <sysmodule/sysmodule.h>
#include <sys/event_queue.h>

/**
 * PPU LV2 Kernel Services & SPU Management (PSL1GHT v2):
 * Provides low-level LV2 syscalls and SPU thread allocation controls for the CBE.
 */
#include <ppu-lv2.h>
#include <lv2/spu.h>
#include <lv2/process.h>
#include <time.h>

#ifndef SysLoadModule
#define SysLoadModule sysModuleLoad
#endif
#ifndef sys_ppu_thread_get_id
#define sys_ppu_thread_get_id sysThreadGetId
#endif
#ifndef sys_ppu_thread_create
#define sys_ppu_thread_create sysThreadCreate
#endif
#ifndef sys_event_queue_receive
#define sys_event_queue_receive sysEventQueueReceive
#endif

#include "arch/threads.h"
#include "arch/atomic.h"
#include "arch/arch.h"
#include "main.h"
#include "service.h"
#include "misc/callout.h"
#include "misc/md5.h"
#include "misc/str.h"
#include "text/text.h"
#include "notifications.h"
#include "fileaccess/fileaccess.h"
#include "arch/halloc.h"
#include "ps3.h"

extern int sysUtilGetSystemParamInt(int, int *);

/**
 * @brief Web browser visibility state flag.
 *
 * In legacy PSL1GHT v1 builds, this symbol was exported by ps3_webpopup.c
 * through the Sony sysutil web browser overlay API (<sysutil/web.h>).
 * In modern PSL1GHT v2, proprietary web overlay headers have been deprecated.
 * This flag is defined here and defaulted to 0 (hidden) to satisfy the linker
 * dependency referenced by the glw_ps3 rendering pipeline without overhead.
 */
int browser_visible = 0;

static void replace_gamefile(const char *name);

// #define EMERGENCY_EXIT_THREAD
static uint64_t ticks_per_us;

static callout_t memlogger;


static uint64_t
mftb(void)
{
  uint64_t ret;
  asm volatile ("1: mftb %[tmp];       "
		"   cmpwi 7, %[tmp], 0;"
		"   beq-  7, 1b;       "
		: [tmp] "=r" (ret):: "cr7");
  return ret;
}

static prop_t *sysprop;
static prop_t *memprop;
static prop_t *tempprop;
static prop_t *hddprop;

#define LOW_MEM_LOW_WATER  5 * 1024 * 1024
#define LOW_MEM_HIGH_WATER 15 * 1024 * 1024


typedef struct {
  uint64_t page_fault_ppu;
  uint64_t page_fault_spu;
  uint64_t page_in;
  uint64_t page_out;
  uint32_t pmem_total;
  uint32_t pmem_used;
  uint64_t time;
} vm_statistics;




static void
memlogger_fn(callout_t *co, void *aux)
{
  static int low_mem_warning;
  static int pagein_history[4];
  static int pageout_history[4];
  static int historyptr;
  int pagein;
  int pageout;

  callout_arm(&memlogger, memlogger_fn, NULL, 1);

  struct {
    uint32_t total;
    uint32_t avail;
  } meminfo;

  vm_statistics vs;
  extern uint32_t heap_base;

  Lv2Syscall2(312, heap_base, (uint64_t)&vs);
#if 0
  TRACE(TRACE_DEBUG, "VM",
	"pfppu=%"PRId64" pfspu=%"PRId64" pin=%"PRId64" pout=%"PRId64" "
	"pmem=%d kB/%d kB",
	vs.page_fault_ppu,
	vs.page_fault_spu,
	vs.page_in,
	vs.page_out,
	vs.pmem_used / 1024,
	vs.pmem_total / 1024);
#endif
  pagein  = vs.page_in  - pagein_history[historyptr];
  pageout = vs.page_out - pageout_history[historyptr];

  pagein_history[historyptr] = vs.page_in;
  pageout_history[historyptr] = vs.page_out;

  historyptr = (historyptr + 1) & 3;

  Lv2Syscall1(352, (uint64_t) &meminfo);

  prop_set(memprop, "systotal", PROP_SET_INT, meminfo.total / 1024);
  prop_set(memprop, "sysfree",  PROP_SET_INT, meminfo.avail / 1024);

  struct mallinfo mi = mallinfo();
  prop_set(memprop, "arena",        PROP_SET_INT, mi.arena / 1024);
  prop_set(memprop, "activeMem",    PROP_SET_INT, mi.uordblks / 1024);
  prop_set(memprop, "inactiveMem",  PROP_SET_INT, mi.fordblks / 1024);

  prop_set(memprop, "pagein", PROP_SET_INT, pagein / 4);
  prop_set(memprop, "pageout", PROP_SET_INT, pageout / 4);

  if(gconf.enable_mem_debug) {

    TRACE(TRACE_DEBUG, "MEM",
          "SysTotal: %d kB, "
          "SysFree: %d kB, "
          "Memory Used: %d kB, "
          "Fragments: %d, "
          "Inactive: %d kB",
          meminfo.total / 1024,
          meminfo.avail / 1024,
          mi.uordblks / 1024,
          mi.ordblks,
          mi.fordblks / 1024);
  }

  if(meminfo.avail < LOW_MEM_LOW_WATER && !low_mem_warning) {
    low_mem_warning = 1;
    notify_add(NULL, NOTIFY_ERROR, NULL, 5,
	       _("System is low on memory (%d kB RAM available)"),
	       meminfo.avail / 1024);
  }

  if(meminfo.avail > LOW_MEM_HIGH_WATER)
    low_mem_warning = 0;

  uint32_t temp;
  Lv2Syscall2(383, 0, (uint64_t)&temp); // CPU temp
  prop_set(tempprop, "cpu", PROP_SET_INT, temp >> 24);
  Lv2Syscall2(383, 1, (uint64_t)&temp); // RSX temp
  prop_set(tempprop, "gpu", PROP_SET_INT, temp >> 24);

  /* Throttle physical HDD filesystem querying to every 10 seconds to eliminate disk I/O latency stalls */
  static int hdd_poll_counter = 0;
  if(++hdd_poll_counter >= 10) {
    hdd_poll_counter = 0;
    uint64_t size, avail;
    int r = Lv2Syscall3(840,
                        (uint64_t)"/dev_hdd0/game/" APPID "/",
                        (uint64_t)&size,
                        (uint64_t)&avail);

    if(!r) {
      prop_set(hddprop, "avail", PROP_SET_FLOAT, avail / 1000000000.0);
      prop_set(hddprop, "size", PROP_SET_FLOAT,   size / 1000000000.0);
    }
  }

}




/**
 *
 */
int64_t
arch_get_ts(void)
{
  return mftb() / ticks_per_us;
}


/**
 *
 */
typedef struct rootfsnode {
  LIST_ENTRY(rootfsnode) link;
  char *name;
  service_t *service;
  int mark;
} rootfsnode_t;
 
static LIST_HEAD(, rootfsnode) rootfsnodes;

/**
 *
 */
static void
scan_root_fs(callout_t *co, void *aux)
{
  struct dirent *d;
  struct stat st;
  DIR *dir;
  char fname[1050];
  char dpyname[64];
  rootfsnode_t *rfn, *next;


  LIST_FOREACH(rfn, &rootfsnodes, link)
    rfn->mark = 1;

  callout_arm(co, scan_root_fs, NULL, 1);

  if((dir = opendir("/")) == NULL)
    return;

  while((d = readdir(dir)) != NULL) {
    if(strncmp(d->d_name, "dev_", strlen("dev_")))
      continue;
    if(!strncmp(d->d_name, "dev_flash", strlen("dev_flash")))
      continue;

    snprintf(fname, sizeof(fname), "/%s", d->d_name);
    if(stat(fname, &st))
      continue;

    if((st.st_mode & S_IFMT) != S_IFDIR)
      continue;

    LIST_FOREACH(rfn, &rootfsnodes, link)
      if(!strcmp(rfn->name, d->d_name))
	break;

    if(rfn == NULL) {
      rfn = malloc(sizeof(rootfsnode_t));
      rfn->name = strdup(d->d_name);

      snprintf(fname, sizeof(fname), "file:///%s", d->d_name);

      const char *name = d->d_name;
      const char *type = "other";
      if(!strcmp(name, "dev_hdd0")) {
	name = "PS3 HDD";
      } else if(!strncmp(name, "dev_usb", strlen("dev_usb"))) {
	snprintf(dpyname, sizeof(dpyname), "USB Drive %d",
		 atoi(name + strlen("dev_usb")));
	type = "usb";
	name = dpyname;
      }

      else if(!strcmp(name, "dev_bdvd") ||
	      !strcmp(name, "dev_ps2disc")) {
	name = "BluRay Drive";
	type = "bluray";
      }

      rfn->service = service_create_managed(name, name, fname, type, NULL, 0, 1,
					    SVC_ORIGIN_MEDIA);
      LIST_INSERT_HEAD(&rootfsnodes, rfn, link);
    }
    rfn->mark = 0;
  }
  closedir(dir);
  
  for(rfn = LIST_FIRST(&rootfsnodes); rfn != NULL; rfn = next) {
    next = LIST_NEXT(rfn, link);
    if(!rfn->mark)
      continue;

    LIST_REMOVE(rfn, link);
    service_destroy(rfn->service);
    free(rfn->name);
    free(rfn);
  }

}





void
my_trace(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  fflush(stdout);
}

/**
 * @brief Platform-specific diagnostic trace output routine for PS3.
 *
 * Directs logging output to standard console output (stdout) with immediate flushing,
 * ensuring all engine diagnostic logs (themes, universe hierarchy, RSX state, fonts)
 * appear in real time on the RPCS3 TTY terminal and hardware debugger consoles.
 *
 * @param level Diagnostic severity level.
 * @param prefix Subsystem tag prefix (e.g. "RSX", "GLW", "NAV").
 * @param str Formatted diagnostic message string.
 */
void
trace_arch(int level, const char *prefix, const char *str)
{
  printf("[%s] %s\n", prefix, str);
  fflush(stdout);
}


#ifdef EMERGENCY_EXIT_THREAD
/**
 *
 */
static void *
emergency_thread(void *aux)
{
  struct sockaddr_in si = {0};
  int s;
  int one = 1, r;
  struct pollfd fds;

  s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(int));
  si.sin_family = AF_INET;
  si.sin_port = htons(31337);

  if(bind(s, (struct sockaddr *)&si, sizeof(struct sockaddr_in)) == -1) {
    TRACE(TRACE_ERROR, "ER", "Unable to bind");
    return NULL;
  }

  fds.fd = s;
  fds.events = POLLIN;

  while(1) {
    r = poll(&fds, 1 , 1000);
    if(r > 0 && fds.revents & POLLIN)
      exit(0);
  }
  return NULL;
}
#endif


/**
 *
 */
static void
ps3_early_init(int argc, char **argv)
{
  char buf[PATH_MAX], *x;

  hts_mutex_init(&thread_info_mutex);


  netInitialize();
  netCtlInit();

  extern void *__netMemory;
  ticks_per_us = Lv2Syscall0(147) / 1000000;
  my_trace("Ticks per µs = %ld  netlib memory at:%p\n",
           ticks_per_us, __netMemory);


  if(argc == 0) {
    my_trace(APPNAMEUSER" starting from ???\n");
    return;
  }
  my_trace(APPNAMEUSER" starting from %s\n", argv[0]);
  gconf.max_video_buffer_size = 64;
  gconf.binary = strdup(argv[0]);

  snprintf(buf, sizeof(buf), "%s", argv[0]);
  x = strrchr(buf, '/');
  if(x == NULL) {
    my_trace(APPNAMEUSER" starting but argv[0] seems invalid");
    exit(0);
  }
  x++;
  *x = 0;
  gconf.dirname = strdup(buf);
  strcpy(x, "settings");
  gconf.persistent_path = strdup(buf);
  strcpy(x, "cache");
  gconf.cache_path = strdup(buf);
  SysLoadModule(SYSMODULE_RTC);

  thread_info_t *ti = malloc(sizeof(thread_info_t));
  snprintf(ti->name, sizeof(ti->name), "main");
  sys_ppu_thread_get_id(&ti->id);
  hts_mutex_lock(&thread_info_mutex);
  LIST_INSERT_HEAD(&threads, ti, link);
  hts_mutex_unlock(&thread_info_mutex);

#ifdef EMERGENCY_EXIT_THREAD
  r = sys_ppu_thread_create(&tid, (void *)emergency_thread, 0,
				2, 16384, 0, (char *)"emergency");
  if(r) {
    my_trace("Failed to create emergency thread: %x", r);
    exit(0);
  }
#endif

  my_trace("The binary is: %s\n", gconf.binary);
}


/**
 *
 */
static void
preload_fonts(void)
{
  /* Load Sony system fonts at runtime from /dev_flash without redistributing them */
  freetype_load_default_font("file:///dev_flash/data/font/SCE-PS3-RD-R-LATIN2.TTF", 0);
  freetype_load_default_font("file:///dev_flash/data/font/SCE-PS3-VR-R-LATIN2.TTF", 100);
  freetype_load_default_font("file:///dev_flash/data/font/SCE-PS3-NR-R-JPN.TTF", 101);
  /* Priority 102 is reserved for bundled NotoSansArabic-Regular.ttf so Arabic
     glyphs resolve consistently before SCE-PS3-DH-R-CGB.TTF. */
  freetype_load_default_font("file:///dev_flash/data/font/SCE-PS3-YG-R-KOR.TTF", 103);
  freetype_load_default_font("file:///dev_flash/data/font/SCE-PS3-DH-R-CGB.TTF", 104);
  freetype_load_default_font("file:///dev_flash/data/font/SCE-PS3-CP-R-KANA.TTF", 105);

}

const char *
arch_get_system_type(void)
{
  return "PS3";
}


/**
 *
 */
void
arch_get_random_bytes(void *ptr, size_t size)
{
  uint8_t tmp[0x10];
  while(size > 0) {
    size_t copy = MIN(size, sizeof(tmp));
    Lv2Syscall2(984, (u64)&tmp[0], sizeof(tmp));
    memcpy(ptr, tmp, copy);
    ptr += copy;
    size -= copy;
  }
}



/**
 *
 */
void *
halloc(size_t size)
{
#define ROUND_UP(p, round) ((p + (round) - 1) & ~((round) - 1))

  size_t allocsize = ROUND_UP(size, 64*1024);
  u32 taddr;

  if(Lv2Syscall3(348, allocsize, 0x200, (u64)&taddr))
    panic("halloc(%d) failed", (int)size);

  return (void *)(uint64_t)taddr;
}


/**
 *
 */
void
hfree(void *ptr, size_t size)
{
  Lv2Syscall1(349, (uint64_t)ptr);
}


/**
 *
 */
static void
set_device_id(void)
{
  uint8_t digest[16];

  md5_decl(ctx);
  md5_init(ctx);

  union net_ctl_info info;

  if(!netCtlGetInfo(NET_CTL_INFO_ETHER_ADDR, &info))
    md5_update(ctx, info.ether_addr.data, 6);

  md5_final(ctx, digest);
  bin2hex(gconf.device_id, sizeof(gconf.device_id), digest, sizeof(digest));

  uint8_t platinfo[0x18] = {0};
  int v = Lv2Syscall1(387, (uint64_t)platinfo);
  if(v == 0) {
    snprintf(gconf.os_info, sizeof(gconf.os_info), "PS3 %d.%d%x",
             platinfo[0],
             platinfo[1],
             platinfo[2]);

    strcpy(gconf.device_type, "PS3 ");
    memcpy(gconf.device_type + 4, platinfo+8, 8);
  }

}


/**
 * @brief Converts epoch time to local calendar time using POSIX standard localtime_r.
 *
 * Replaces the deprecated Sony/PSL1GHT v1 rtc.h conversion pipeline (rtc_convert_time_to_datetime,
 * rtc_convert_utc_to_localtime) with standard C reentrant calendar calculation.
 *
 * @param now Pointer to the source UNIX epoch time in seconds.
 * @param tm Destination pointer to the broken-down calendar time structure.
 *
 * @complexity Time: O(1). Space: O(1).
 */
void
arch_localtime(const time_t *now, struct tm *tm)
{
  if(now == NULL || tm == NULL)
    return;

  /*
   * Convert seconds since epoch into broken-down time format according
   * to current system timezone configured in GameOS XMB settings.
   */
  localtime_r(now, tm);
}


void
arch_exit(void)
{
  if(gconf.exit_code == APP_EXIT_STANDBY) {
    unlink("/dev_hdd0/tmp/turnoff");
    Lv2Syscall3(379, 0x100, 0, 0 );
  }
  if(gconf.exit_code == APP_EXIT_RESTART)
    sysProcessExitSpawn2(gconf.binary, 0, 0, 0, 0, 1200, 0x70);

  exit(gconf.exit_code);
}


static  sys_event_queue_t crash_event_queue;

static void *
exec_catcher(void *aux)
{
  sys_event_t event;

  while(1) {
    int ret = sys_event_queue_receive(crash_event_queue, &event,
				      100 * 1000 * 1000);

    if(ret)
      continue;
    thread_dump();

    exit(0);
  }
  return NULL;
}

typedef sys_event_queue_attr_t sys_event_queue_attribute_t;


static int no_sfo_overwrite;

static void
ps3_dev_opts(void (*addopt)(const char *title, const char *id, int *valp))
{
  addopt("Don't overwrite SFO file", "no_sfo_overwrite", &no_sfo_overwrite);
}

/**
 *
 */
int
main(int argc, char **argv)
{
  int v;
  ps3_early_init(argc, argv);

  /* Cell PPE is a single-core dual-issue in-order processor.
   * Restrict global concurrency to 1 to avoid L1/L2 cache thrashing,
   * pipeline stalls, and thread contention with GameOS, audio, and RSX. */
  gconf.concurrency = 1;
  gconf.can_standby = 1;
  gconf.trace_level = TRACE_DEBUG;
  gconf.arch_dev_opts = ps3_dev_opts;
  gconf.log_server_ipv4 = 0;
  gconf.log_server_port = 0;

  load_syms();

  my_trace("The binary is: %s\n", gconf.binary);
  set_device_id();

  // Time format
  if(!sysUtilGetSystemParamInt(0x115, &v)) {
    gconf.time_format_system = v ? TIME_FORMAT_24 : TIME_FORMAT_12;
  }

  main_init();

  sysprop = prop_create(prop_get_global(), "system");
  memprop = prop_create(sysprop, "mem");
  prop_set(memprop, "vmstat", PROP_SET_INT, 1);
  tempprop = prop_create(sysprop, "temp");
  hddprop = prop_create(sysprop, "hdd");
  callout_arm(&memlogger, memlogger_fn, NULL, 1);

#if ENABLE_PS3_VDEC
  TRACE(TRACE_DEBUG, "SPU", "Initializing SPUs");
  lv2SpuInitialize(6, 0);
#endif

  TRACE(TRACE_DEBUG, "SYSTEM", "System version %s", gconf.os_info);

  sys_event_queue_attribute_t attr = {
    .attr_protocol = 2,
    .type = 1,
  };
  
  int r;
  r = Lv2Syscall4(128, (intptr_t)&crash_event_queue,(intptr_t)&attr, 0, 64);

  r = Lv2Syscall1(944, crash_event_queue);
  sys_ppu_thread_t tid;

  r = sys_ppu_thread_create(&tid, (void *)exec_catcher, 0,
			    2, 16384, 0, (char *)"execcatcher");
  (void)r;


  preload_fonts();

  static callout_t co;
  scan_root_fs(&co, NULL);

  if(!no_sfo_overwrite) {
    replace_gamefile("PARAM.SFO");
    replace_gamefile("ICON0.PNG");
  }

  extern void glw_ps3_start(void);
  glw_ps3_start();

  main_fini();
  arch_exit();
}


int
arch_pipe(int pipefd[2])
{
  int fd;
  struct sockaddr_in si = {0};
  socklen_t addrlen = sizeof(struct sockaddr_in);

  if((fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) == -1)
    return -1;

  si.sin_family = AF_INET;
  si.sin_addr.s_addr = htonl(0x7f000001);

  if(bind(fd, (struct sockaddr *)&si, sizeof(struct sockaddr_in))) {
    close(fd);
    return -1;
  }

  if(getsockname(fd, (struct sockaddr *)&si, &addrlen)) {
    close(fd);
    return -1;
  }

  if(listen(fd, 1)) {
    close(fd);
    return -1;
  }

  if((pipefd[0] = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) == -1) {
    close(fd);
    return -1;
  }

  if(connect(pipefd[0], (struct sockaddr *)&si, addrlen) < 0) {
    close(fd);
    close(pipefd[0]);
    return -1;
  }
  
  addrlen = sizeof(struct sockaddr_in);
  pipefd[1] = accept(fd, (struct sockaddr *)&si, &addrlen) ;
  close(fd);
  if(pipefd[1] == -1) {
    close(pipefd[0]);
    return -1;
  }

  return 0;
}


/**
 *
 */
static void
overwrite_gamefile(int fd, const void *buf, int size, const char *name)
{
  if(lseek(fd, 0, SEEK_SET) != 0)
    return;
  if(write(fd, buf, size) != size)
    return;
  ftruncate(fd, size);
  TRACE(TRACE_INFO, "SYSTEM", "%s updated", name);
}


/**
 *
 */
static void
replace_gamefile(const char *name)
{
  char path[256];
  snprintf(path, sizeof(path), "%s/%s", app_dataroot(), name);

  fa_handle_t *fh = fa_open(path, NULL, 0);

  if(fh == NULL) {
    return;
  }
  int size = fa_fsize(fh);
  char *buf = malloc(size);

  int r = fa_read(fh, buf, size);
  fa_close(fh);
  if(r != size) {
    free(buf);
    return;
  }

  snprintf(path, sizeof(path), "%s/../%s", gconf.dirname, name);
  int fd = open(path, O_RDWR);

  if(fd != -1) {
    struct stat st;
    if(fstat(fd, &st) != -1) {
      if(st.st_size == size) {
        char *buf2 = malloc(st.st_size);
        if(buf2 != NULL) {
          int x = read(fd, buf2, st.st_size);
          if(x == st.st_size) {
            if(memcmp(buf, buf2, x)) {
              overwrite_gamefile(fd, buf, size, name);
            }
          }
          free(buf2);
        }
      } else {
        overwrite_gamefile(fd, buf, size, name);
      }
    }
    close(fd);
  }
  free(buf);
}

/**
 * POSIX gethostname() shim for PSL1GHT/newlib (required by portlibs libsmb2.a).
 */
int gethostname(char *name, size_t len);

int
gethostname(char *name, size_t len)
{
  if(name == NULL || len == 0) {
    errno = EINVAL;
    return -1;
  }

  snprintf(name, len, "ps3");
  return 0;
}

/**
 * POSIX fcntl() shim for PSL1GHT sockets (required by portlibs libsmb2.a).
 *
 * libsmb2's set_nonblocking() relies on fcntl(F_GETFL/F_SETFL, O_NONBLOCK),
 * while newlib's stub returns ENOSYS. Map O_NONBLOCK on SOCKET_FD_MASK handles
 * directly to GameOS netSetSockOpt(SOL_SOCKET, SO_NBIO).
 */
int
fcntl(int fd, int cmd, ...)
{
  if((fd & SOCKET_FD_MASK) == 0) {
    errno = ENOSYS;
    return -1;
  }

  const s32 s = (s32)(fd & ~SOCKET_FD_MASK);

  switch(cmd) {
  case F_GETFL: {
    int nbio = 0;
    socklen_t len = sizeof(nbio);
    if(netGetSockOpt(s, SOL_SOCKET, SO_NBIO, &nbio, &len) < 0)
      return 0;
    return nbio ? O_NONBLOCK : 0;
  }

  case F_SETFL: {
    va_list ap;
    int flags;
    int nbio;

    va_start(ap, cmd);
    flags = va_arg(ap, int);
    va_end(ap);

    nbio = (flags & O_NONBLOCK) ? 1 : 0;
    if(netSetSockOpt(s, SOL_SOCKET, SO_NBIO, &nbio, sizeof(nbio)) < 0) {
      errno = EINVAL;
      return -1;
    }
    return 0;
  }

  default:
    errno = ENOSYS;
    return -1;
  }
}
