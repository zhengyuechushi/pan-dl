#pragma once

/* 0.19.0 待机保持（参照 ps5-baidupan 真机验证过的三个系统调用；0.22.3 起
 * 自动/永不休眠不再用 PowerTick 把主机钉在 1000，见下）。
 *
 * 按键待机或系统自动待机后先进入 MAIN_ON_STANDBY（500），之后进入深度
 * 睡眠（300，断网、进程冻结）：没有保持请求时实测约 10 秒；有请求在续、
 * 然后停续时约 1 分钟（最后一次请求过期）。sceSystemStateMgrRequestToKeepMainOnStandby(name)
 * 请求保持在 500，请求会自己过期，需要每 5 秒用两个名字轮流续；任务结束不再续，
 * 主机照常睡。sceSystemServicePowerTick() 重置自动待机计时（使系统不进 500）：
 * 0.22.3 起只在有 USB 等非安全盘 RUNNING 任务、或待机休眠模式为关闭且仍有任务/
 * 安装时每 30 秒调一次；安全盘任务/安装与永不休眠不调，让系统计时器把 1000 送进
 * 500，再由上面的保持请求把主机按在 500 继续任务（息屏、低功耗）。不阻止手动
 * 按电源键。sceSystemStateMgrGetCurrentState() 读电源状态（13.60 实测状态在返回
 * 值里，仍传一个缓冲区兜底）。
 *
 * 只用这三个接口；不要凭名字去试别的系统调用（ps5-baidupan 实测
 * ExtendShutdownTimer 返回成功但无效，还会让主机卡在深度睡眠只能断电）。
 *
 * 0.24.1：等待用户输入（压缩包密码 / 覆盖确认）的暂停任务也保活——自动模式下
 * 继续每 5 秒续 RequestToKeepMainOnStandby 停在 500，让页面可访问、等用户提交；
 * 否则停止续期后实测约 1 分钟落 300 断网（无任何保活时系统自行待机 1000 -> 500
 * 再约 10 秒落 300）。关闭（0）不因等待输入保活。 */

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
