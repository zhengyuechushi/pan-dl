/* Portions of this file are taken from owendswang/ps5-web-file-manager
 * (GPL-3.0-or-later), the payload whose process name and /api/exit behaviour are
 * confirmed working on real hardware. The startup sequence is deliberately kept
 * byte-for-byte equivalent where possible: name first, then reap old instances,
 * then bind. Anything that has to happen before serving goes below that block.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 3, or (at your option) any
 * later version.
 */

#include <signal.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef __SCE__
#include <sys/syscall.h>
#include <sys/sysctl.h>
#endif

#include "api.h"
#include "boot.h"
#include "build.h"
#include "dl.h"
#include "inst.h"
#include "launcher.h"
#include "notify.h"
#include "power.h"
#include "websrv.h"

/* The process list renders PROCESS_NAME (build.h keeps it next to APP_NAME).
 * Keep the .elf suffix. */

/* 8888 is taken by other payloads on this console (ps5-web-file-manager uses it
 * by default), and a silent step to 8889 was the reason a browser could reach a
 * different plugin's UI at the address it was told to open. Serve on 8520 and
 * only walk forward a short distance, so the port stays predictable: the
 * home-screen entry's deeplinkUri is rewritten to whatever port was taken
 * (src/launcher.c), so the icon keeps pointing at this server. */
#define DEFAULT_PORT 8520
#define PORT_SPAN 32

static int
port_available(unsigned short port) {
  struct sockaddr_in addr;
  int fd;
  int ret;

  if((fd = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
    perror("socket");
    return -1;
  }
  if(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &(int){1}, sizeof(int)) < 0) {
    perror("setsockopt");
    close(fd);
    return -1;
  }
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(port);

  ret = !bind(fd, (struct sockaddr *)&addr, sizeof(addr));
  close(fd);
  return ret;
}

static unsigned short
find_available_port(unsigned short start, unsigned short span) {
  unsigned int last = (unsigned int)start + span;
  unsigned int port;

  if(last > 65535) {
    last = 65535;
  }
  for(port = start; port <= last; port++) {
    int available = port_available((unsigned short)port);
    if(available < 0) {
      return 0;
    }
    if(available) {
      return (unsigned short)port;
    }
  }
  return 0;
}

#ifdef __SCE__
/* Walk the kernel process table and return the pid of another process whose
 * ki_tdname equals `name`. Same offsets as the reference payload: 72 = ki_pid,
 * 447 = ki_tdname, and the first int of each record is ki_structsize. */
static pid_t
find_pid(const char *name) {
  int mib[4] = {1, 14, 8, 0};
  pid_t mypid = getpid();
  pid_t pid = -1;
  size_t buf_size = 0;
  uint8_t *buf;

  if(sysctl(mib, 4, 0, &buf_size, 0, 0)) {
    perror("sysctl");
    return -1;
  }
  if(buf_size < 512 || !(buf = malloc(buf_size))) {
    return -1;
  }
  if(sysctl(mib, 4, buf, &buf_size, 0, 0)) {
    perror("sysctl");
    free(buf);
    return -1;
  }

  for(uint8_t *ptr = buf; ptr + 512 <= buf + buf_size;) {
    int ki_structsize = *(int *)ptr;
    pid_t ki_pid = *(pid_t *)&ptr[72];
    char *ki_tdname = (char *)&ptr[447];

    if(ki_structsize < 512 || ptr + ki_structsize > buf + buf_size) {
      break;
    }
    ptr += ki_structsize;
    if(!strcmp(name, ki_tdname) && ki_pid != mypid) {
      pid = ki_pid;
    }
  }

  free(buf);
  return pid;
}

/* The address a phone or PC on the same LAN has to open. A UDP connect sends
 * no packet: it only asks the kernel which source address the default route
 * would use, which is the console's LAN address. Falls back to 本机IP when the
 * console has no route yet — the port in the URL is still right. */
static void
lan_address(char *out, size_t cap) {
  int fd;
  struct sockaddr_in sa;
  socklen_t slen = sizeof(sa);

  snprintf(out, cap, "%s", "本机IP");
  fd = socket(AF_INET, SOCK_DGRAM, 0);
  if(fd < 0) {
    return;
  }
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons(53);
  inet_pton(AF_INET, "8.8.8.8", &sa.sin_addr);
  if(connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0 &&
     getsockname(fd, (struct sockaddr *)&sa, &slen) == 0 &&
     sa.sin_family == AF_INET && sa.sin_addr.s_addr != htonl(INADDR_ANY)) {
    char ip[INET_ADDRSTRLEN];

    if(inet_ntop(AF_INET, &sa.sin_addr, ip, sizeof(ip))) {
      snprintf(out, cap, "%s", ip);
    }
  }
  close(fd);
}

/* 启动通知，插件样式：名字、版本、作者、可点的地址（IP:端口）。
 * "Debug:" 标题是系统给 payload 通知的分类，不由这里决定。
 * boot.log 里同步记一行同样的内容，通知没弹出来时至少还能对上号。 */
static void
notify_startup(unsigned short port) {
  char ip[64];
  char tail[64];
  char msg[256];

  lan_address(ip, sizeof(ip));
  if(port == DEFAULT_PORT) {
    tail[0] = 0;
  } else {
    snprintf(tail, sizeof(tail), "（%u 被占用）", (unsigned)DEFAULT_PORT);
  }
  snprintf(msg, sizeof(msg), "%s v%s (c) %s\nhttp://%s:%u%s",
           APP_NAME, APP_VERSION, APP_AUTHOR, ip, (unsigned)port, tail);
  notify_user("%s", msg);

  for(char *p = msg; *p; p++) {
    if(*p == '\n') {
      *p = ' ';
    }
  }
  boot_trace("通知已发出: %s", msg);
}
#endif

int
main(int argc, char **argv) {
  unsigned short port;
#ifdef __SCE__
  unsigned short notified_port = 0;
  pid_t pid;
#endif

  (void)argc;
  (void)argv;

#ifdef __SCE__
  /* Statement one, exactly like the reference payload. Nothing may run before
   * this: a single early return used to leave the loader's name in place and
   * made the rename look impossible. */
  syscall(SYS_thr_set_name, -1, PROCESS_NAME);
#endif

  /* From here on every step leaves a line in <data>/boot.log. The case this
   * exists for is the one where nothing happens at all: no process, no
   * notification, no page. The file then says whether the ELF never loaded,
   * died during init, or is serving somewhere else. Kept outside __SCE__ so the
   * Linux build exercises the same trail in CI.
   *
   * boot_reset normally ran already, from the asset constructor, so that this
   * run's header sits above the constructor's own line. It is idempotent and
   * this call is the fallback for a build where that constructor never ran. */
  boot_reset();
  boot_trace("main 进入, build %s, pid %d", BUILD_ID, (int)getpid());
  boot_watch_signals();

#ifdef __SCE__
  /* One instance per console. A stale copy that moved to the next port would
   * otherwise keep serving an older build, and requests sent to the announced
   * port could land on it instead. Bounded on purpose: if the kernel will not
   * let the old one go, serving is more useful than spinning here forever with
   * no port open.
   *
   * Both names are reaped. The rename to Pan-DL left every 0.12 payload on the
   * console under the old name, and a payload that only knows itself would
   * happily start next to one of them: old process on 8520, new one on 8521,
   * two queues on one disk. */
  for(int round = 0; round < 2; round++) {
    const char *name = round ? LEGACY_PROCESS_NAME : PROCESS_NAME;

    for(int tries = 0; tries < 5; tries++) {
      if((pid = find_pid(name)) <= 0) {
        break;
      }
      boot_trace("发现旧实例 %s pid %d, 正在结束", name, (int)pid);
      if(kill(pid, SIGKILL)) {
        perror("kill");
        boot_trace("结束旧实例失败: %s", strerror(errno));
        break;
      }
      sleep(1);
    }
  }
  boot_trace("旧实例清理结束");
#endif

  /* Before anything reads or writes the data directory: 0.12 kept it under a
   * name that no longer exists in this build, and renaming it here is what
   * carries the queue and both logins across the upgrade. */
  boot_migrate_data_dir();

  puts(PROCESS_NAME);
  printf("build: %s\n", BUILD_ID);
  fflush(stdout);

  signal(SIGPIPE, SIG_IGN);
  signal(SIGCHLD, SIG_IGN);

  boot_trace("api_init 开始");
  api_init();
  boot_trace("api_init 完成");
  /* 0.19.0 待机保持：电源状态/保活线程与待机守卫在服务起来前就开始跑，
   * 这样队列里恢复的任务在第一个待机到来时已经受守卫保护。 */
  if(power_start() != 0) {
    boot_trace("待机保活线程未启动");
  }

  while(1) {
    /* 8520 is not a preference, it is the address every bookmark already has.
     * When it looks taken, the usual occupant is the previous copy of this
     * payload: SIGKILL closes the listener, but the kernel needs a moment, and
     * a reload issued straight after a reload hits that window. Waiting once
     * and looking again is the difference between "icon still works" and
     * "notification says 8521, page says connection refused" - the old process
     * was killed but its port had already been written into the icon. */
    if(!port_available(DEFAULT_PORT)) {
      boot_trace("端口 %u 被占用，等 2 秒后重试", DEFAULT_PORT);
      sleep(2);
    }
    port = find_available_port(DEFAULT_PORT, PORT_SPAN);
    if(!port) {
      fprintf(stderr, "no available port in %u..%u\n", DEFAULT_PORT,
              DEFAULT_PORT + PORT_SPAN);
      boot_trace("端口 %u..%u 全被占用", DEFAULT_PORT, DEFAULT_PORT + PORT_SPAN);
      /* Nothing to serve on: say so out loud instead of retrying forever with
       * no evidence, then keep trying in case the other plugin exits. */
      notify_user("%s v%s (c) %s\n端口 %u..%u 全被占用\n无法启动服务",
                  APP_NAME, APP_VERSION, APP_AUTHOR, DEFAULT_PORT,
                  DEFAULT_PORT + PORT_SPAN);
      sleep(5);
      continue;
    }

    printf("listening on port %u\n", (unsigned)port);
    fflush(stdout);
    if(port == DEFAULT_PORT) {
      boot_trace("监听端口 %u", (unsigned)port);
    } else {
      boot_trace("监听端口 %u（%u 被别的进程占着，不是本 payload 的旧实例）",
                 (unsigned)port, DEFAULT_PORT);
    }
    api_set_port(port);

    /* 图标挂到 /icon0.png（页面 favicon）。这一步只是往 asset 链表插一个
     * 节点，没有系统调用，必须放在 websrv 起来之前：那张表没有锁。 */
    launcher_serve_icon();

#ifdef __SCE__
    /* 通知排在注册之前，中间不许插任何可能阻塞的东西。
     *
     * 0.12.0 是"先同步注册、再通知"：注册一卡住，通知没发出去、端口也没起
     * 来，屏幕上什么都没有 —— 加载成功和加载失败在用户眼里完全一样。现在
     * "端口是多少"永远是第一条能看见的信息，也是日志对不上的时候唯一的锚点。 */
    if(notified_port != port) {
      notify_startup(port);
      notified_port = port;
    }
#endif

    /* 主屏幕条目在后台线程里注册，立刻返回。安装器是系统调用，真机上可能
     * 几十秒不返回，卡在这里就等于整个 payload 起不来。失败只影响图标。 */
    if(launcher_start(port)) {
      boot_trace("主屏幕条目 %s: %s", launcher_title_id(), launcher_status());
    }

    websrv_listen(port);
    boot_trace("websrv_listen 返回, stop=%d", websrv_stop_requested());
    if(websrv_stop_requested()) {
      break;
    }
    /* websrv_listen returned on its own (accept error or a listener that the
     * console's rest mode broke). Rebind promptly: a page opened right after
     * waking up should not have to wait out a long backoff. */
    sleep(1);
  }

  printf("exiting on request\n");
  fflush(stdout);
  boot_trace("收到退出请求");
  /* Let running downloads see the flag and flush their progress: a restart then
   * continues from the .part instead of starting the file again. */
  power_stop();
  dl_shutdown();
  inst_shutdown();
  return 0;
}
