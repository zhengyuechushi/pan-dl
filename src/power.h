#pragma once

/* 0.19.0 待机保持（参照 ps5-baidupan 真机验证过的三个系统调用）。
 *
 * 按键待机后系统先进 MAIN_ON_STANDBY（500），约 10 秒后进入深度睡眠（300，
 * 断网、进程冻结）。sceSystemStateMgrRequestToKeepMainOnStandby(name) 请求
 * 保持在 500，请求会自己过期，需要每 5 秒用两个名字轮流续；任务结束不再续，
 * 主机照常睡。sceSystemServicePowerTick() 重置自动待机计时，传输期间每 30 秒
 * 调一次（不影响手动按电源键）。sceSystemStateMgrGetCurrentState() 读电源状态
 * （13.60 实测状态在返回值里，仍传一个缓冲区兜底）。
 *
 * 只用这三个接口；不要凭名字去试别的系统调用（ps5-baidupan 实测
 * ExtendShutdownTimer 返回成功但无效，还会让主机卡在深度睡眠只能断电）。 */

#define POWER_STATE_WORKING 1000
#define POWER_STATE_MAIN_ON_STANDBY 500
#define POWER_STATE_SUSPEND_ON_GOING 300
#define POWER_STATE_UNKNOWN (-1)

/* 启动电源/保活线程。启动时调一次 RequestToKeepMainOnStandby 并记下返回码：
 * 0 正常，0xffffffb2 表示固件没有这个功能（之后按关闭处理）。 */
int power_start(void);
void power_stop(void);

/* 最近一次采样到的电源状态（1000 / 500 / 300），初始 1000。 */
int power_current_state(void);
int power_is_quiet(void);

/* -1 未知，0 固件不支持（0xffffffb2），1 可用。 */
int power_keep_supported(void);

/* 当前是否正在续 RequestToKeepMainOnStandby（页面显示“保持已生效”）。 */
int power_keeping(void);
