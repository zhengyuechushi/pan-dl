/* 0.19.0 待机保持：电源状态线程 + 保活线程 + 守卫调度。
 *
 * 规则只有一条：能保活的盘（/data、M.2 原始挂载）上的任务继续跑，请求主机
 * 保持在 MAIN_ON_STANDBY；不能保活的盘（USB 等）由 dl_standby_guard() 在进入
 * 500 后 1 秒内暂停并关文件，唤醒、盘回来后自动续传。已经交给 Sony 安装器的
 * 任务（inst_active）无论文件在哪个盘都保活到装完——这是用户拍板的方案 A。
 * 0.24.1 起，暂停等压缩包密码 / 覆盖确认的任务（waiting）在自动模式下也算
 * 保活对象：主机停在 500 等用户提交，不然约 1 分钟后落 300 断网。
 *
 * 主机端（Linux 构建）三个接口是桩：状态恒为 1000、保持/计时返回 0，这样
 * `make linux` 与 CI 冒烟能跑通同一条线程与接口，不会碰任何 PS5 符号。 */

#include "power.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "boot.h"
#include "dl.h"
#include "inst.h"

#ifdef __SCE__
int sceSystemServicePowerTick(void);
int sceSystemStateMgrRequestToKeepMainOnStandby(const char *name);
int sceSystemStateMgrGetCurrentState(unsigned int *out);
#endif

#define POWER_POLL_MS 1000
#define POWER_TICK_MS 30000
#define POWER_KEEP_MS 5000
#define POWER_WAKE_GRACE_MS 15000
#define POWER_KEEP_NAME_A "pan-dl A"
#define POWER_KEEP_NAME_B "pan-dl B"
#define POWER_UNSUPPORTED_CODE 0xffffffb2u

static volatile int g_stop;
static volatile int g_state = POWER_STATE_WORKING;
static volatile int g_quiet;
static volatile int g_keep_supported = -1;
static volatile int g_keeping;
static volatile int g_last_keep_rc;

static long long
mono_ms(void) {
  struct timespec ts;

  if(clock_gettime(CLOCK_MONOTONIC, &ts)) {
    return 0;
  }
  return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static long long
wall_ms(void) {
  struct timeval tv;

  if(gettimeofday(&tv, NULL)) {
    return 0;
  }
  return (long long)tv.tv_sec * 1000LL + tv.tv_usec / 1000LL;
}

static int
sample_state(void) {
#ifdef __SCE__
  unsigned int out[16];
  int r;
  unsigned int st;

  memset(out, 0, sizeof(out));
  r = sceSystemStateMgrGetCurrentState(out);
  st = (unsigned int)r;
  /* 13.60 实测状态在返回值里；个别固件可能写进 out，两种都认。 */
  if(st != POWER_STATE_WORKING && st != POWER_STATE_MAIN_ON_STANDBY &&
     st != POWER_STATE_SUSPEND_ON_GOING &&
     (out[0] == POWER_STATE_WORKING ||
      out[0] == POWER_STATE_MAIN_ON_STANDBY ||
      out[0] == POWER_STATE_SUSPEND_ON_GOING)) {
    st = out[0];
  }
  return (int)st;
#else
  return POWER_STATE_WORKING;
#endif
}

static int
keep_call(const char *name) {
#ifdef __SCE__
  return sceSystemStateMgrRequestToKeepMainOnStandby(name);
#else
  (void)name;
  return 0;
#endif
}

static void
tick_call(void) {
#ifdef __SCE__
  (void)sceSystemServicePowerTick();
#else
#endif
}

static void *
power_thread(void *arg) {
  long long mono_prev = mono_ms();
  long long wall_prev = wall_ms();
  long long wake_until = 0;
  long long last_tick = 0;
  long long last_keep = 0;
  int prev_state = POWER_STATE_WORKING;
  int next_name = 0;
  int last_quiet = -1;
  int pinned = 0;
  int inst_prev = 0;
  int wait_keep_prev = 0;

  (void)arg;
  while(!g_stop) {
    long long mono = mono_ms();
    long long wall = wall_ms();
    long long dw = wall - wall_prev;
    long long dm = mono - mono_prev;
    int st = sample_state();
    int quiet;
    int inst;
    int safe = 0;
    int unsafe = 0;
    int wait = 0;
    int pin;
    int tick;
    int mode;
    int want_keep;
    int wait_keep;

    /* 主机睡过一觉：墙钟跳得比单调钟多；深度睡眠唤醒后还可能从 300/500 回到
     * 1000。两种情况都进入 15 秒唤醒宽限：这期间不恢复任务，等 USB/M.2 挂好。 */
    if(dw > dm + 5000) {
      wake_until = mono + POWER_WAKE_GRACE_MS;
      boot_trace("待机保活：检测到主机休眠过（墙钟 +%llds），进入唤醒宽限 %ds",
                 dw / 1000, POWER_WAKE_GRACE_MS / 1000);
    }
    if((prev_state == POWER_STATE_MAIN_ON_STANDBY ||
        prev_state == POWER_STATE_SUSPEND_ON_GOING) &&
       st == POWER_STATE_WORKING) {
      wake_until = mono + POWER_WAKE_GRACE_MS;
      boot_trace("待机保活：主机唤醒（电源状态 %d -> %d），%ds 后恢复待机暂停的任务",
                 prev_state, st, POWER_WAKE_GRACE_MS / 1000);
    }
    if(st != prev_state) {
      boot_trace("待机保活：电源状态 %d -> %d", prev_state, st);
      prev_state = st;
    }
    g_state = st;
    mono_prev = mono;
    wall_prev = wall;

    quiet = (st == POWER_STATE_MAIN_ON_STANDBY ||
             st == POWER_STATE_SUSPEND_ON_GOING ||
             mono < wake_until) ? 1 : 0;
    g_quiet = quiet;
    if(quiet != last_quiet) {
      boot_trace("待机守卫：%s（电源状态 %d）",
                 quiet ? "进入静默：非安全盘任务暂停，安全盘继续"
                       : "恢复活动：等待恢复待机暂停的任务",
                 st);
      last_quiet = quiet;
    }
    dl_standby_guard(quiet);

    mode = dl_standby_mode();
    inst = inst_active();
    dl_power_running(&safe, &unsafe, &wait);
    /* 0.22.3：自动/永不休眠不再一律用 PowerTick 把主机钉在 1000。
     *   - 只有安全盘任务或安装：不阻止系统自动待机，由系统计时器把 1000 送进
     *     500，我们随后用 RequestToKeepMainOnStandby 把主机保持在 500（息屏、
     *     低功耗，下载/解压/安装继续）；任务结束停止续期后落 300（有保活残留时
     *     实测约 1 分钟；无保活时系统自行待机 1000 -> 500 后约 10 秒）。
     *   - 存在 USB 等非安全盘的 RUNNING 任务：仍每 30 秒 PowerTick 保持 1000，
     *     因为进入 500 后守卫会先暂停 USB 任务，它没法在 500 下继续下载。
     *   - 关闭（0）：沿用旧行为（有任务/安装就 PowerTick），但不请求保持，手动/
     *     自动待机后按系统默认落 300。
     * 永不休眠（2）没有任务也算 pin：自动待机到 500 后一直保持不落 300。
     * 0.24.1：暂停等待用户输入（压缩包密码 / 覆盖确认）的任务在自动（1）下也
     * 算 pin——不续期主机约 1 分钟就会落 300，页面断网、密码根本没机会提交。
     * 只续保持请求让主机停在 500，不 PowerTick；关闭（0）保持现状不受影响。 */
    pin = inst || safe > 0 || unsafe > 0 || mode == 2 ||
          (mode != 0 && wait > 0);
    tick = pin && (unsafe > 0 || mode == 0);
    if(pin) {
      if(!pinned) {
        if(mode == 2 && !inst && safe == 0 && unsafe == 0 && wait == 0) {
          boot_trace("待机保活：永不休眠，允许系统自动待机并在 500 保持主机在线");
        } else if(wait > 0 && !inst && safe == 0 && unsafe == 0) {
          boot_trace("待机保活：任务等待用户输入（等待输入=%d），"
                     "不阻止自动待机，到 500 后保持在线等待操作", wait);
        } else if(tick) {
          boot_trace("待机保活：USB 任务/关闭模式进行中（任务 安全盘=%d 非安全盘=%d，"
                     "等待输入=%d 安装=%d），PowerTick 保持 1000",
                     safe, unsafe, wait, inst);
        } else {
          boot_trace("待机保活：安全盘任务/安装进行中（安全盘=%d 非安全盘=%d，"
                     "等待输入=%d 安装=%d），不阻止自动待机，到 500 后保持在线",
                     safe, unsafe, wait, inst);
        }
      }
    } else if(pinned) {
      boot_trace("待机保活：没有进行中的任务/安装/等待输入，停止保活");
    }
    pinned = pin;

    wait_keep = (mode == 1 && wait > 0) ? 1 : 0;
    if(wait_keep != wait_keep_prev) {
      if(wait_keep) {
        boot_trace("待机保活：等待输入保活开始（等待输入=%d，压缩包等密码/覆盖确认）",
                   wait);
      } else {
        boot_trace("待机保活：等待输入保活结束（等待输入=%d）", wait);
      }
      wait_keep_prev = wait_keep;
    }

    if(tick) {
      if(last_tick == 0 || mono - last_tick >= POWER_TICK_MS) {
        if(last_tick == 0) {
          boot_trace("待机保活：PowerTick 开始（保持 1000）");
        }
        tick_call();
        last_tick = mono;
      }
    } else {
      if(last_tick != 0 && pin) {
        boot_trace("待机保活：PowerTick 停止（改为允许自动待机到 500）");
      }
      last_tick = 0;
    }

    if(inst != inst_prev) {
      boot_trace("待机保活：安装保活 %s", inst ? "开始（保活到安装拉取结束）" : "结束");
      inst_prev = inst;
    }

    /* 自动（1）：安全盘/非安全盘上有 RUNNING 任务、或有任务在等用户输入
     * （压缩包密码/覆盖确认），就续请求（非安全盘会被守卫在 1 秒内暂停，暂停
     * 落地后 unsafe 归零才停止续请求，这样暂停过程中不会掉进深度睡眠）；安装
     * 进行中则无论文件在哪个盘都保活到装完。永不休眠（2）不依赖任务，一直续
     * 请求。请求在 1000 时就已开始续，系统自动待机进入 500 的瞬间就能接住。
     * 关闭（0）不请求保持。 */
    want_keep = g_keep_supported != 0 &&
                (mode == 2 ||
                 (mode == 1 && (safe > 0 || unsafe > 0 || wait > 0 || inst)));
    if(!want_keep) {
      if(g_keeping) {
        boot_trace("待机保活：停止请求保持（模式=%d 任务=%d 等待输入=%d 安装=%d 支持=%d）",
                   mode, safe + unsafe, wait, inst, g_keep_supported);
        g_keeping = 0;
      }
      last_keep = 0;
    } else {
      if(!g_keeping) {
        boot_trace("待机保活：开始请求保持在待机准备态（模式=%d 任务=%d 等待输入=%d 安装=%d）",
                   mode, safe + unsafe, wait, inst);
        g_keeping = 1;
      }
      if(last_keep == 0 || mono - last_keep >= POWER_KEEP_MS) {
        const char *nm = next_name ? POWER_KEEP_NAME_B : POWER_KEEP_NAME_A;
        int rc = keep_call(nm);

        next_name ^= 1;
        last_keep = mono;
        if(rc != g_last_keep_rc) {
          boot_trace("待机保活：RequestToKeepMainOnStandby=%d (0x%08X)",
                     rc, (unsigned)rc);
          g_last_keep_rc = rc;
        }
        if(rc == 0) {
          g_keep_supported = 1;
        } else if((unsigned)rc == POWER_UNSUPPORTED_CODE) {
          g_keep_supported = 0;
          g_keeping = 0;
          boot_trace("待机保活：固件不支持 RequestToKeepMainOnStandby"
                     "（0xffffffb2），按关闭处理");
        }
      }
    }
    usleep(POWER_POLL_MS * 1000);
  }
  return NULL;
}

int
power_start(void) {
  pthread_t th;
  pthread_attr_t attr;
  int rc;
  int started = -1;

  g_stop = 0;
  g_state = sample_state();
  rc = keep_call(POWER_KEEP_NAME_A);
  g_last_keep_rc = rc;
  if(rc == 0) {
    g_keep_supported = 1;
  } else if((unsigned)rc == POWER_UNSUPPORTED_CODE) {
    g_keep_supported = 0;
  } else {
    g_keep_supported = -1;
  }
  boot_trace("待机保活：初始化 电源状态=%d RequestToKeepMainOnStandby=%d (0x%08X) %s",
             g_state, rc, (unsigned)rc,
             rc == 0 ? "已支持" :
             ((unsigned)rc == POWER_UNSUPPORTED_CODE ? "固件不支持" : "返回未知"));

  if(pthread_attr_init(&attr) == 0) {
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256u * 1024u);
    started = pthread_create(&th, &attr, power_thread, NULL);
    pthread_attr_destroy(&attr);
  } else {
    started = pthread_create(&th, NULL, power_thread, NULL);
    if(started == 0) {
      pthread_detach(th);
    }
  }
  if(started != 0) {
    boot_trace("待机保活：无法创建电源线程");
    return -1;
  }
  return 0;
}

void
power_stop(void) {
  g_stop = 1;
  g_keeping = 0;
}

int
power_current_state(void) {
  return g_state;
}

int
power_is_quiet(void) {
  return g_quiet;
}

int
power_keep_supported(void) {
  return g_keep_supported;
}

int
power_keeping(void) {
  return g_keeping;
}
