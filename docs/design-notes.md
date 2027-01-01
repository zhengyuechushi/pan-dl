# 设计说明（接手前必读）

这份文档只写「代码为什么长这样」，不重复功能说明。凡是看起来奇怪的地方，
基本都对应一次真机事故，改之前先读一遍。

## 线程模型

| 谁 | 在哪 | 为什么 |
|---|---|---|
| HTTP 请求处理 | 一条 MHD 内部轮询线程，**串行** | 工具链链接的 ELF 没有 `PT_TLS` 段，`__thread` 会静默退化成普通全局变量（共享且无告警）。串行化让所有 `static` 工作缓冲真正私有，也避免每连接一个线程时的栈大小不可控。请求都是短请求，串行不构成瓶颈 |
| 下载 | 每个任务一条 detached 线程，栈 512 KB | 一次尝试的栈帧约 30 KB（`http_result` 带 cookie jar、请求头副本、HTTP 客户端缓冲）。`pthread_attr_setstacksize` 显式给值，不赌平台默认 |
| 图标注册 | 一条 detached 线程，先 `usleep(1.5s)` | 安装器是系统调用，真机可能几十秒不返回。放在 `websrv_listen()` 之前会拖死整个 payload（0.12.0 事故） |
| 待机保活 | 一条 detached 线程，栈 256 KB，1 秒一轮 | 电源状态查询、PowerTick、RequestToKeepMainOnStandby 都是系统调用；常驻轮询不能占下载线程，也不能在 HTTP 串行线程里睡。启动时先同步试一次保持接口，把「固件不支持」提前到日志里 |

## 锁与落盘

- `g_lock`：任务数组、队列状态、`g_dir`、`g_limit[]`、`g_running[]`。
- `g_cfg_lock`：只保护 `settings.txt`。`save_settings()` 会在持有 `g_lock` 的路径里被调用
  （`dl_set_default_dir`、`dl_set_limit`），所以它不能再去抢 `g_lock`。**加锁顺序永远是
  `g_lock` → `g_cfg_lock`，不允许反向。**
- 落盘一律 `写 .tmp → fclose → rename`：`downloads.txt`、`settings.txt` 都是。
  断电或被杀时，磁盘上要么是旧的完整文件，要么是新的完整文件。
- `dl_set_default_dir` 在设置前后各做一次 `chmod(dir, 0777)`：`mkdir` 的权限位会被 umask
  削成 0755，而这台主机上 `/data/homebrew` 下其它内容都是 0777。

## 下载落盘

```
<dir>/<name>.part  →  fsync  →  rename  →  <dir>/<name>
```

- 只留 `.part`：中断后能续，不会留一个「看起来完整」的截断文件。
- `name` 允许带 `/`（网盘文件夹靠它还原目录树），每个路径段由 `sanitize_name()` 单独清洗：
  去掉开头的 `/`、把 `.` / `..` 段替换成 `_`、丢掉段首的空格和点、非法字符换成 `_`。
  **这是唯一允许写文件的入口，任何新入口都必须走它。**
- 打开用 `O_RDWR | O_CREAT, 0777` 后再 `fchmod(fd, 0777)`，理由同 umask。
- 已存在且非空的同名文件直接判「已完成，跳过」；`.part` 非空则带 `Range` 续传。
- 剩不到 64 MB 时在下载前就报错，不写到一半失败。

## 直链懒加载

队列里存的是 fid，不是签名直链。下载真正开始时才 `quark_direct` 换一条新直链。
原因：夸克直链约一小时过期，排在大文件后面的任务会拿到已经失效的签名（HTTP 412）。
重试、重新下载同样会重新换直链，所以链接过期能自愈。前提是会话 cookie 仍有效。

## HTTP 客户端与 TLS

- 自己写，不用 libcurl：只需要 GET/POST、Range、重定向、chunked 四种能力，引入 autoconf
  的 libcurl 只会给交叉编译多开一条会失败的路。每个请求 `Connection: close`，没有连接池要维护。
- 自带 mbedTLS，不用系统的 `libSceSsl`：SDK 存根只对「该模块已加载进本进程」有效，
  payload 无法预知，失败时只有一句没有信息量的错误。自带是唯一可离线验证的选择，代价是体积。
- 响应体按 256 KB 块读（`net_read` 循环读满一块再写）：mbedTLS 一次只交回 16 KB 记录，
  按记录写会把大文件拖成几十万次 `read`+`write`。

## 页面与资源

- 单文件 `assets/index.html`（无框架、无构建步骤），二维码编码器是独立的 `assets/qrcode.js`。
- 两者都被 `gen-asset-module.py` **gzip 后 `.incbin` 进 ELF**，运行时从内存链表匹配路径，
  **完全不碰文件系统**（所以没有路径穿越可谈）。资源按 16 KiB 对齐，页面稍微变长就可能让
  ELF 整块 +16384 字节，属正常。
- 好处是图标、页面、二进制永远同版本；坏处是 `grep -a "<文案>" xxx.elf` 查不到，
  要扫 `\x1f\x8b\x08` 再用 `zlib.decompressobj(31)` 解出来查。
- 页面自己带 `PAGE_V`，与 `APP_VERSION` 不一致时顶部出黄条；服务端所有响应
  `Cache-Control: no-store`。这两条一起堵「看的是上一版页面却以为功能没做」。

## 诊断

- `<data>/boot.log`：构造 → main → 端口 → icon → 注册，每一步一行。上限 120 KB，滚动留一代。
- 口诀：**这次一行没加 = ELF 没加载；有「main 进入」没「监听端口」= 早期崩；
  有「监听端口」没「通知已发出」= 被阻塞在两者之间。**
- 下载的每个文件记 开始/完成/卡住/重试，失败时附 CDN 原话和 URL 实际长度。

## 安装方式与省空间（0.22.0，0.24.2 首次使用默认勾选自动选择与省空间；红线）

- **安装方式只有两个开关**：`自动选择`（`stream`，默认 1）与 `先下后装`（`inst_after`，默认
  0），二选一、也可以都不选（`dl_set_stream` / `dl_set_inst_after` 设 1 时互清另一个；两项都
  为 0 时清 `trim`，`dl_set_stream_trim` 也拒绝在两项都未选时打开；`load_settings` 归一旧配置：
  两项同时为 1 按先下后装）。**不要退回成两个都能勾或禁用态互斥**。都不选时不自动安装、压缩包
  不解压，页面隐藏整行「省空间」。
- **首次使用默认值（0.24.2）**：`g_stream_install = 1`、`g_trim_install = 1`。没有
  `settings.txt` 时 `load_settings()` 直接返回、保留这两个默认值，页面首次加载即勾选「自动选择」
  与「省空间」；已有 `settings.txt` 按其保存值沿用（老用户存的是 `trim=0` 就仍是未勾选，重新
  勾选仍需 6 秒内二次确认）。两项安装方式都被取消时仍由设置入口清掉 `trim` 并落盘 `trim=0`，
  不会在下次启动被默认值重新打开。
- **省空间（`trim=`）只决定安装完成后删不删原文件**：
  - **自动选择**：`.pkg/.fpkg` 与单卷存储模式压缩包走边下边装（`auto_stream_on()`）；
    **先下后装**：二者完整下载后再装；**其它压缩包两种模式一致**：下载 → 解压 → 删原压缩包 →
    安装最大 pkg。两模式是否自动安装由 `auto_install_on()`（`stream || inst_after`）统一门控。
  - 省空间关：保留原文件（`.pkg`、单卷存储模式压缩包、最大 pkg 都保留；压缩包原包仍按解压
    流程在解压后删除）；省空间开：安装数据拉完后删除（`.pkg` 整包或分块、原压缩包、最大 pkg）。
- **只有存储模式（Path A）能边下边装**：单卷、未加密、非固实、`method == 0`、`pack_size ==
  pkg_size` 的 RAR/ZIP，预检记 `store_direct=1`；仅当 `auto_stream_on() && can_range &&
  total >= SEG_MIN_BYTES` 才置 `store_stream=1` 走 `dl_archive_store_stream()`（分片下载 +
  `inst_stream_begin_at()` 偏移映射供数，尾部 3 片优先）。否则（先下后装、包太小、不支持
  Range）回到普通完整下载，完成后由 worker 的 `dl_store_direct_install()` 用同一偏移映射直装
  （`inst_stream_begin_at` → `inst_stream_mark(0, pkg_size)` → `inst_stream_done`）。
- **删除时机与监视**：存储压缩包在安装期间不能删（回环源正在读它）。省空间开启时，边下边装
  路径在下载完成（`inst_stream_owned` 为真）后、完整下载直装路径在发起安装后，调用
  `post_inst_watch_start(task, final, name, 2)`；`post_inst_watch_thread` 等
  `inst_local_pull_done()` 判定供数完成后删除原压缩包并把任务改为 `DL_INSTALLED` /
  `notkept=1`。未勾省空间时该监视只记日志保留原文件。删包判定失败会重试 10 次（监视可能早于
  worker 落定任务状态启动）；删文件必须经 `storage_io()` 映射（M.2 原始挂载）。
- **供数完成判定（`inst_local_pull_done`）**：`inst_stream_begin_at` 必须分配 4 KiB 已发位图
  （`g_local_bits`，按 pkg 相对坐标标记，偏移映射与普通流式共用），且
  `local_pull_finished_locked()` 对流式会话要求 `g_stream_finished`。去掉任何一条都会让存储
  压缩包/直装安装完成后无法删原包，或下载未完成就误判完成。
- **不要再接入压缩模式 Path B**（`rar_stream_run` / `zip_stream_run` 顺序流式解压）：PS5 安装器
  先读包尾元数据，压缩流必须从头解到末尾，安装与下载几乎不重叠；且内置 libarchive 在 Pan-DL
  主进程里吃字典内存、不支持断点续传、多连接还要额外压缩缓存。压缩模式（RAR m1–m5 / ZIP
  Deflate）、加密、分卷、pkg 跨卷一律走「完整下载 → `wfm-7zip-helper` 解压 → 安装最大 pkg」。
- **安装器未接管 / 中断的兜底**：Path A 边下边装下载完成后若 `inst_stream_owned()` 为假，保留
  `archive_after=1`，worker 走标准 helper 解压流程（压缩包已完整落盘，不重下）。不要删掉这条
  兜底；完整下载直装失败同样保留压缩包，不影响任务已完成状态。
- **不设独立开关**：页面/设置里不要再加 `stream_rar` 之类开关；旧 `stream_rar` 设置已删。
  存储模式预检与普通压缩包共用 `dl_archive_after_attempt()`，改预检时不要跳过加密、分卷、
  pkg 跨卷、字典上限与磁盘检查（存储直装的空间峰值只算「剩余压缩包 + 32 MiB」）。

## 待机与保活（0.19.0，0.22.2 增加永不休眠，0.22.3 允许自动待机到 500 再保持，0.24.1 等待输入也保活；红线）

- **只能调三个真机验证过的 SysAbi 符号**：`sceSystemStateMgrGetCurrentState`（状态在返回值里，
  也兼容出参）、`sceSystemServicePowerTick`（重置自动待机计时，约每 30 秒一次）、
  `sceSystemStateMgrRequestToKeepMainOnStandby(name)`（请求保持在 500，会过期，需每 5 秒用
  `pan-dl A` / `pan-dl B` 两个名字轮换续）。**不要猜别的接口**：`ExtendShutdownTimer` 实测
  返回成功但会卡死。固件返回 `0xffffffb2` 表示不支持，按关闭处理。
- **待机休眠模式三档（0.22.2；0.22.3 调整保活策略）**：`standby=` 0 关闭 / 1 自动（默认）/ 2 永不休眠。
  **0.22.3 起自动/永不休眠不再一律 `PowerTick` 把主机钉在 1000**：安全盘任务/安装进行中（以及永不休眠
  无任务时）不调 `PowerTick`，让系统待机计时器把 1000 送进 500，再每 5 秒续 `RequestToKeepMainOnStandby`
  把主机保持在 500（息屏、低功耗，下载/解压/安装继续）；任务/安装结束停止续期后落 300——有保活请求
  残留时实测约 1 分钟（56 秒，系统要等最后一次保持请求过期），没有任何保活时系统自行待机
  `1000 -> 500` 后约 10 秒（实测 11 秒）落 300。
  请求在 1000 时就已经开始续，进入 500 的瞬间能接住。**只有存在 USB 等非安全盘的 RUNNING 任务、或模式为
  关闭（0）且仍有任务/安装时**才每 30 秒 `PowerTick` 保持 1000——因为进 500 后守卫会先暂停 USB 任务，
  它无法在 500 下继续；关闭模式只是不请求保持，沿用旧 PowerTick 行为。固件不支持保持接口
  （`0xffffffb2`）时按关闭处理（自动待机进 500 后无法保持会落 300；关闭模式下仍 PowerTick）。
  守卫静默逻辑（USB 暂停等）与模式无关。
- **等待用户输入期间保活（0.24.1）**：`dl_power_running(&safe, &unsafe, &waiting)` 第三项统计
  `state == DL_PAUSED && (need_pwd || need_overwrite)` 的任务（压缩包密码、覆盖确认）。自动（1）下
  `waiting > 0` 与安全盘任务同属 `pin`（`mode != 0 && wait > 0`），不 `PowerTick`，只每 5 秒续
  `RequestToKeepMainOnStandby` 让主机停在 500（页面可访问、能提交密码），直到用户提交（任务回
  RUNNING 保活无缝衔接）或取消/任务消失。关闭（0）不因等待输入保活（保持原语义）；永不休眠（2）
  本来就保活。**不要放宽到普通手动暂停**：用户有意暂停不续期；也不要把等待输入放进 `unsafe`，
  它不需要 PowerTick 保持 1000。
- **非安全盘绝不允许开着文件进深度睡眠**：USB（`/mnt/usbN`）等盘上只要有打开的文件，主机进
  300 深度睡眠后唤醒会卡死。做法是把「静默期」（状态 500/300，或唤醒后 15 秒宽限）作为守卫信号：
  静默期队列不放行非安全盘任务；运行中的非安全盘任务先记 `standby_pause` 再暂停（保留
  `.part` / `.part.map`、由 worker 关掉 fd），唤醒后只恢复自己暂停且目录可访问的任务。
  若待机打断了压缩包解压，记 `standby_reextract`，唤醒后带覆盖标记重新解压。
- **安全盘**：`/data` 始终安全；M.2（`/mnt/ext1` 视图）只在 `/mnt/original_m2` 这个目录存在
  （即映射可用）时算安全；其它一律按不安全处理。判断集中在 `src/storage.c`。
- **M.2 读写必须走原始挂载**：`/mnt/ext1` 是显示视图，真实 IO 用 `/mnt/original_m2` 下的同路径。
  下载、解压、安装、`/api/fs/list` 都经 `storage_io()` 映射；落盘与页面仍用视图路径，不要
  在队列/任务结构里改成原始路径。新增任何直接碰文件系统的入口都要先过 `storage_io()` 和
  `storage_is_safe()`。
- **USB 上已交给安装器的任务不暂停**：`inst_task_busy(id)` 为真（安装仍在进行）时跳过待机暂停，
  由 `inst_active()` 让保活线程继续保活（续保持；仅当还有 USB 等非安全盘 RUNNING 任务或关闭模式时
  才 PowerTick），直到安装器把数据拉完
  （流式安装要等 finished 且空闲 30 秒、本机安装要等已被拉取完或启动 180 秒内视为在拉取）。
  这条与待机模式开关无关：只要安装进行中就要保活。
- **监听自愈**：`websrv_listen` 每 2 秒 `poll` 一次，发现墙钟跳变、poll 异常、accept 失败或
  `websrv_probe_self(port)` 连不上 `127.0.0.1:port` 就返回，主循环重建监听。不要改回阻塞
  `accept`；休眠/网络切换后端口会在但不再响应请求。
- 真机前提：PS5 设置里打开「保持网络连接」，否则主机仍会在后台切断网络。

## 固件兼容（0.23.0；红线）

- payload 启动先走 SDK 的 `crt/kernel.c::__kernel_init()`：它按固件号（`sce_proc_param->sdk_ps5_ver`）
  查表填 `KERNEL_ADDRESS_*` 与内核读写字。**表里没有的固件号直接 `return -ENOSYS`，进程在 `main`
  之前就退出**，表现是没通知、没端口、`boot.log` 没有本次 `main 进入`。
- v0.43 的 SDK 只到 13.60，v0.50 只到 14.22；14.23/14.40/14.42 是后来提交的
  （上游 `dfcd88c5` 含全部 14.00–14.42，14.40 与 14.42 共用一套偏移）。所以
  `ps5/Dockerfile` 固定从该提交源码编译 SDK，不下载旧 zip；**不要退回 v0.43/v0.50 的 zip**，
  否则 14.xx 支持立刻消失。构建时与 CI 都断言 SDK 源码含 `case 0x14420000`、ELF 含 14.42 的
  偏移常量。
- Pan-DL 自己不用裸内核地址：`kernel_set_ucred_*` / `kernel_dynlib_*` 都在 SDK 里，随 SDK 一起
  拿到 14.xx 支持。`find_pid()` 的 sysctl 进程表偏移（72/447）与 `AppInstallTitleDir` 注册方式
  和参考项目一致，14.xx 未改；若 14.xx 上图标注册失败，看 `注册条目失败 0x...`，服务本身不受影响。
- 14.xx 的越狱链可能只把 elfldr 绑在 `127.0.0.1:9021`：从电脑 `nc <PS5-IP> 9021` 不通是链路
  限制，不是 payload 问题，改用主机上的 Payload Manager 加载。
- 解压 helper 是独立 ELF，同样受 SDK 固件表限制；14.xx 要配用新 SDK 编的
  `wfm-7zip-helper.elf`（WFM v26.06-1 及以后），旧 helper 起不来时 Pan-DL 回退内置解压。
- ShadowMountPlus 的 14.00/14.10 TestKit ShellCore 偏移只服务它自己的游戏挂载/注册；Pan-DL
  不走 ShellCore，不引入这些偏移。

## 压缩包解压与删除时机（0.24.0；红线）

- **原压缩包/分卷只能在任务状态持久化之后删**：`archive_finish_commit()` 只记结果
  （`fallback_pkg`、`fallback_is_after=1`），不碰文件；worker 在 `save_locked()` 写出
  `DL_INSTALLED` 之后，才在安装分支调用 `archive_remove_sources(t, done_arc_split)`。旧顺序
  「解压成功 → `unlink` 原包/删分卷 → 存状态」掉电重启后任务还在队列里、原包却没了，只能整包重下。
  **不要为了“省一行”把删除挪回解压函数**；CI 断言 `archive_finish_commit` 里没有 `unlink` /
  `arc_split_remove_archives`，且 `archive_remove_sources` 调用位于 worker 的 `save_locked()` 之后。
- `clear_archive_secret()` 会清 `arc_split` / `arc_extracting` / `arc_ex_*` / `arc_space_pause`，
  所以 worker 在调用前先把 `arc_split` 记到 `done_arc_split`，`archive_remove_sources()` 依赖它判断
  走分卷清理（删全组 + `arc_split_keep_siblings()` 清临时字段/保留任务 + 再 `save_locked()` 一次）还是单包 `unlink`。
  **0.30.3 起**解压成功不再移除同组其它已完成卷的队列任务（见下方“分卷解压后保留队列任务”）。
- **分卷峰值空间预检**（`dl_split_space_preflight()`，只在 `dl_split_preflight()` 的 `can_range` 之后
  调用）：RAR 分卷用 `rar_split_scan_volume()`（`rar_pick_pkg_mode(..., need_pkg=0)`，本卷无 pkg 也
  算成功）逐卷累计解压产物。**跨卷条目只计末段**：RAR4 `SPLIT_AFTER`（`0x0002`）、RAR5
  `HFL_SPLITAFTER`（`0x0010`）的段在 `rar_acc_unp` 里跳过，否则把所有分卷扫一遍会把中间段重复
  计入。RAR 头加密的分卷扫不了，加密条目（本地不计数）与非 RAR 分卷（`.7z.001`/`.zip.001`）的解压
  产物也不计入，只在日志注明；取链/探测/扫描失败记 `跳过分卷峰值空间预检（…）` 并清组内
  `arc_space_checked`，**不能因为预检失败挡住下载**。预检通过/暂停后都会给组内成员置
  `arc_space_checked=1`（或暂停时清 0），避免每卷各扫一遍/恢复后不复查。
- 空间不足暂停整组用 `arc_split_pause_space()`（保留 `.part`，运行中的卷置 `pause+cancel` 由 worker
  落暂停态），并给成员置 `arc_space_pause=1`；`dl_resume()` 看到该标记会把同组被空间暂停的卷一起
  带回队列（`arc_space_checked` 已清 0，重新排队后会再预检），页面按单任务「继续」即可整组恢复。
- **不含 pkg 的压缩包不阻断下载**（`dl_archive_after_attempt()` 的 `RAR_PICK_NOPKG`、
  `dl_archive_after_finish_inner()` 内置 `RAR_RUN_NOPKG` 与 helper 解压后 `find_largest_pkg()` 找不到
  三处）：都清 `archive_after = 0` 按普通下载完成（不解压/不安装/保留原压缩包与分卷）。**不要改回
  暂停**：继续后重新预检仍是同样结果，任务会卡死；CI 断言这三处没有 `pause = 1` / `return -2`。
- **只自动安装游戏本体**（0.24.0）：类型判定照 ps5upload `payload/src/pkg_info.c` 的
  `pkg_info_read` / `pkg_info_kind`——`inst_pkg_scan()` 解析 `\x7FCNT` 条目表（头 0x10 条目数、
  0x18 偏移，每项 0x20）→ 0x1000 `PARAM.SFO` 的 `CATEGORY`（gd=本体、gp/dp=补丁、ac=DLC、
  gde/gda/gdc=应用、其余=其它）；`\x7FFIH`（PS5 finalized，0x58 小端 u64 → 内嵌 CNT）在 SFO 没写
  CATEGORY 时看 content_flags(0x78) `0x00100000|0x40000000` → 补丁、content_type(0x74)
  `0x21/0x1B/0x1C` → DLC、其余 → 本体；`\x7FLIH`（PS5 增量补丁，0x30 小端 u64 → CNT）固定补丁。
  **只有 `INST_PKG_GAME` 才自动安装**，补丁/更新包、DLC、应用、其它与解析失败（UNKNOWN）一律跳过
  自动安装——宁可漏装（文件保留，用户可手动装）也不把补丁/DLC 装到主机或装到不兼容的本体上。
  **0.28.3**：`TITLE_ID` 依次取 `PARAM.SFO` 的 `TITLE_ID` → `param.json`（条目 `0x2000`）的
  `titleId`/`contentId` → `content_id`；远程预检（`dl_pkg_decide_remote()`）解析出本体但取不到
  `TITLE_ID` 时不能当作“未安装”直接开始边下边装/省空间（省空间 `notkept=1` 后 worker 不再本地
  复核，会漏掉已安装），必须返回 `DEFER` 让下载完成后由 `dl_pkg_skip_local()` 本地读盘判定；
  预检三种结果（跳过/延后/继续）都写 `boot.log`。
  `inst_title_installed()` 仍要求 `/user/app/<TITLE_ID>`（或 `/mnt/ext0|ext1/app/<TITLE_ID>`，先经
  `storage_io`）里真有 `app.json` / `app.pkg` / `eboot.bin` / `sce_sys/param.sfo` / `sce_sys/param.json`，
  只有空目录不算。**PS5 PKG 安装的游戏目录里是 `app.json` + `app.pkg`（+ `app.crc`），没有 `eboot.bin`
  也未必有 `sce_sys/param.*`**——0.24.0 曾只认后者，导致装好的 PS5 游戏永远判成未安装、重下仍被拉起
  安装（`PPSA30553.pkg` 实测踩到）。`eboot.bin` / `sce_sys/param.*` 保留给 PS4 PKG/fPKG 与文件夹/TitleDir
  安装（homebrew）。已安装记录以 `/user/app/<TITLE_ID>/app.json` 为准（与 singleDPI `is_installed` 一致）。
  任务字段：`inst_skip`（已明确跳过）+ `inst_skip_why`（原因，写进 `t->err`）、`inst_no_stream`
  （预检读不到类型，本次不发起流式安装）。**预检读不到头不能当成 skip**——那样会把正常本体包
  误跳；必须记 `inst_no_stream` 让下载照常完成，再由本地读头决定装或跳过。接入点：
  `dl_attempt()` 大 pkg 边下边装前（`inst_skip`/`inst_no_stream` 同时压住 `use_trim` 与
  `dl_segmented()` 流式分支）、`dl_archive_after_attempt()` 单卷存储模式包预检（跳过则清
  `store_direct`/`store_stream` 按普通文件下载；读不到则完整下载后交给 `dl_store_direct_install()`）、
  `dl_store_direct_install()`（本地按 `arc_data_off`/`arc_pkg_size` 读内嵌 pkg）、
  `archive_finish_commit()`（解压出的最大 pkg 本地判定）以及 worker 对普通 `.pkg/.fpkg` 的本地复核
  （`!inst_stream_owned(t->id)` 守卫：已由本次流式安装接手的不要复查，否则 PS5 装完会把“已安装”
  误报成跳过）。**跳过时的文件处理按是否已解压区分**：未解压的（普通 `.pkg`、预检阶段就跳过/单卷存储
  模式直装包）保留下载文件/原压缩包；`archive_finish_commit()` 解压成功后发现要跳过时，**原压缩包/分卷
  仍按正常收尾删掉，只保留解压出的最大 pkg 与其它解压产物**。实现上跳过分支同样设 `fallback_pkg` +
  `fallback_is_after=1`、`notkept=0`，worker 在状态（`DL_DONE`）落盘后调用 `archive_remove_sources()`，
  再由 `done_skip` 分支直接返回、不调 `inst_start_file()`。不要把删包挪回 `archive_finish_commit()`（掉电
  窗口红线），也不要清掉 `fallback_pkg`——清了 worker 就不知道要删原压缩包/分卷。任务状态写
  「<原因>，已跳过自动安装，下载文件保留」（解压跳过为「…，解压出的安装包保留」）。CI 断言把守类型
  字段、三种头、门禁与提示文案。
- **密码校验时机**：预检（`rar_pick_pkg` / `rar_split_pick_pkg` / `zip_pick_pkg`）只读头判断“是否
  加密”，**不校验密码正确性**；没有密码时暂停要求输入，已有密码（即使错误）也会放行下载。密码在
  解压阶段由 wfm-7zip-helper 校验：返回 `WFM_HLP_BAD_PWD` / `WFM_HLP_PWD_REQUIRED` 时清空 `pwd`、
  置 `need_pwd + pause`，已下载的压缩包/分卷保留不动；重新提交密码后 `dl_attempt()` 命中「文件已
  存在，跳过」直接再次走解压，不重新下载。改动这里时注意保留该行为。
- **解压进度**（`/api/dl/list` 的 `extracting` / `ex_done` / `ex_total`）：helper 走
  `cb.progress = arc_extract_progress`，内置 `zip_extract_local()` / `rar_extract_local()` 走
  `rar_set_extract_progress()` 注册的回调（`dl_init()` 注册一次）；回调只更新内存字段并抢 `g_lock`，
  由 `arc_extract_begin()` / `arc_extract_end()`（worker 线程，未持 `g_lock` 的时段）包住解压调用。
  ZIP 的 `ex_total` 是会被尝试条目的 `file_size` 之和，RAR 用全包扫描 `all_unp_size`（至少按最大
  pkg）；总量未知（0）时页面显示「解压中…」。**不要把这些回调改成在持有 `g_lock` 的路径里
  调用**（解压发生在 worker 无锁段）；页面提示固定放队列底部（`.ext-state`，与 `.inst-state` 安装
  提示同位置），**不要把解压状态塞回压缩包任务卡**（CI 断言 `taskNode()` 内不含 `extracting`）。

## 夸克低速自动换链续传（0.29.0）

- **触发**：`dl_segmented()` 里的看门狗 `seg_speed_mon()`（仅 `t->fid[0]` 且非百度、`g_q_relink`
  开时 `pthread_create` 挂上；worker 全部 join 后置 `pool.mon_stop=1` 再 join，保证线程不比
  `dl_segmented` 的栈变量活得久）。monitor 读 `pool->result/cancelled` 只走 `pool->lock`，写任务
  字段只在退出后由调用线程读取（`pthread_join` 建立先后序）。预热 20 秒；10 秒滑动窗口均速连续
  20 秒低速（< 300 KB/s，或峰值 ≥ 1 MB/s 且 < 峰值 25%）触发。
- **结果码 `SEG_RELINK (-7)`**：monitor 持 `pool->lock` 且 `result==0 && !abort && !cancelled`
  时置 `result=-7`、`abort=1` 后返回；worker 被 `abort_group` 中止，`seg_fetch` 返回 -2，但
  `pool->result` 已是 -7 保持不变，片内偏移照常写进 `pool->part`。**`dl_segmented` 末尾的
  `pool.stream` 中止条件必须豁免 `SEG_RELINK`（与百度 `-4` 同理），省空间分支必须为
  `SEG_RELINK` 单独保留会话、分块与就绪位图**——落到默认的 abort/清目录分支会把边下边装或
  省空间打断。
- **三处重入点**：`dl_attempt` 普通分段循环、`dl_run_trim` 省空间循环、`dl_archive_store_stream`
  存储映射边下边装循环；收到 `SEG_RELINK` 都调用 `quark_direct_fresh()` →
  `snprintf(t->url, ...)` → `dl_set_cookie(quark_download_cookie())`（普通循环还要
  `hdr_snapshot_for()` 刷新本地 `hdrs`）→ `have = total` → `continue` 重入 `dl_segmented`。
  省空间重入靠 `inst_stream_seg_ready` 位图（与百度 `-4` 相同），普通重入靠落盘的 `.part.map`
  （`disk=total` 通过 `map_load` 信任检查），边下边装重入靠 `inst_stream_live()` 为真沿用已发起
  的安装（不重发安装器）。
- **取链失败不失败任务**：`sleep(2)` 后沿用旧直链重入；触发时已记下换链时间与无效计数，冷却
  （60 秒）与熔断（连续 2 次无效 → 停 10 分钟，到期清零）保证不会忙等刷接口。全局 10 秒间隔用
  独立的 `g_qrel_lock/g_qrel_last_ms`，不与 `g_lock` 嵌套。
- **状态字段**（仅内存，`dl_attempt` 开头清零）：`q_relink_n / ws / ts / bad / off / prev_bps /
  q_peak_bps`；阈值宏 `QRL_*` 与 `g_q_relink` 定义在一起；开关 `q_relink=` 的读写在
  `load_settings` / `save_settings`。

## 夸克/直链连接数量可调 + 队列提示对齐百度（0.31.6）

- 后端：`dl.c` 新增 `g_q_conns` / `g_link_conns`（默认 `SEG_CONNS` = 8），`set_bd_conns_value`
  泛化为 `set_conns_value(int *dst, int n)`（1–16 钳制）；`load_settings` 解析
  `q_conns=` / `link_conns=`，`save_settings` 追加两行；`dl_q_conns` / `dl_set_q_conns` /
  `dl_link_conns` / `dl_set_link_conns` 与百度读写同构；新增
  `static int task_conns(const dl_task *t)`，按 `task_src(t)` 返回对应来源的连接数，
  取代 `dl_archive_store_stream` 与 `dl_attempt` 里的
  `task_src(t) == DL_SRC_BAIDU ? dl_bd_conns() : SEG_CONNS`。`dl_json` 与 `api_settings`
  的返回体新增 `q_conns` / `link_conns`，POST 接受同名字段。
- 页面：夸克队列工具栏在 `limitState` 后加「连接数量」`#connSel`（1–16，默认 8）与
  `#connState`，直链队列同样加 `#connSel2` / `#connState2`；`setConns(selId, field, msgId)`
  只提交单个字段；`pollQueue` 回填两个选择器并把 `每任务连接 N 条` 拼进 `#qInfo` /
  `#q2Info`。夸克队列的静态 `.part` 提示替换为 `<p class="note" id="qInfo"></p>`；
  百度网盘卡片底部删除保存位置那一句。
- 测试：`tools/test-page.mjs` 的 0.31.6 用例用局部 `route` 覆盖 `/api/settings` 与
  `/api/dl/list`（外层 route 已被 0.31.0 进度用例替换为只认两个路径的版本，不能再指望
  `DEFAULTS`）；CI 冒烟测试补 `q_conns` / `link_conns` 默认、修改、落盘与钳制。

## 夸克账号详情格式与百度统一（0.31.5）

- `qAcctDetail(d)` 与 `bAcctDetail(d)` 现在完全同构：`昵称` + （有昵称则加一个空格）+
  `（已用 ` + `fmtSize(used_bytes)` + ` / ` + `fmtSize(total_bytes)` + `）`；
  去掉了原来的「 · 共 X，已用 Y」写法。
- `test-page.mjs` 的夸克 Cookie 登录断言由 `/共 1\.0 KB/` 改为
  `/夸克测试 （已用 256 B \/ 1\.0 KB）/`；CI 新增 0.31.5 步骤比对两个格式化函数的模板，
  并断言旧写法（`共 `、`，已用`）已从 `qAcctDetail` 中消失。

## 账号卡片状态与扫码按钮调整（0.31.4）

- 账号卡片结构：`<span class="k">状态 <span class="acct-state bad" id="qState">未登录</span></span>`
  + `<span class="v" id="qStateV"></span>`（百度对应 `bState` / `bStateV`）。状态词用全局
  `.ok`（绿 `#4ade80`）/ `.bad`（红 `#f87171`）着色，`.acct-state` 只控制字号与左间距。
- `acctState(stateId, detailId, logged, detail)` 统一写状态词、颜色类与右侧详情；
  `qAcctDetail(d)` / `bAcctDetail(d)` 生成昵称与容量文本；覆盖扫码成功、Cookie 登录成功、
  状态回填、列目录/入队返回 `need_login`、退出登录等路径。
- `qrBtnLabel(id, logged)` 在登录后把扫码按钮文案设为「重新扫码」，未登录/退出后设回「扫码登录」。
- 删除所有「已登录，下面是网盘根目录。想换账号就点「退出登录」再扫。」赋值，登录成功处清空
  `qrHint` / `bQrHint`；CSS `#qrHint:empty, #bQrHint:empty { display: none; }` 让空提示不占位。
- 夸克页目录卡片标题 `<h2>网盘</h2>` → `<h2>夸克网盘</h2>`。

## 状态页卡片顺序调整（0.31.3）

- `assets/index.html` 的 `#pane-status` 内六个 `.card` 块按新顺序重排：
  运行状态 → 网络自检 → 待机 → 安装方式 → 保存位置 → 结束运行。
- 只移动 DOM 顺序与随块注释（顶部状态页说明、待机 0.19.0 说明、保存路径 0.28.2 说明），
  控件 id 与 JS 查询方式（`getElementById`）均不依赖位置；保存路径仍只有 `#dir` / `#saveDir`
  一个入口，三页入队共用。
- 顺序断言：`tools/test-page.mjs` 检查六个标题/卡片的相对位置，安装方式卡片切片终点由
  `<h2>网络自检</h2>` 改为 `id="saveDirCard"`；CI 中保存位置两处断言改为新顺序并新增
  `Reorder status page cards (0.31.3)`。

## 网络自检明细默认折叠（0.31.2）

- 网络自检卡片保持原来的 `<div class="card">`；`probeRun` 不再把整段文本写进 `#probeOut`，
  改为每测完一个目标就 `appendChild(probeNode(...))`：`probeNode(ok, head, lines)` 生成
  `<details class="probe-item">`，内含 `<summary class="probe-head ok|bad">`（标题行
  「✓/✗ 地址」）与 `<div class="probe-body">`（DNS/TLS/证书/HTTP 明细，`lines.join('\n')`）。
  `details` 不带 `open`，默认折叠；边测边追加使已展开条目不会被后续结果重置。
- 请求失败（`err`）分支同样生成 `✗ 地址` 条目，折叠体为错误信息；`d.ok` 决定
  `summary` 的 `ok`/`bad` 类（CSS 分别给绿色 `#4ade80` 与红色 `#f87171`）。
- `probeLines` 仍返回首行为「✓/✗ 地址」的行数组，`probeRun` 用 `shift()` 拆出标题与明细，
  解析逻辑不变。
- 样式：`details.probe-item` 虚线分隔；`summary` 整行可点、隐藏默认三角，`::before` 自绘 `▸`，
  `[open]` 时旋转 90°；`.probe-body` 缩进、灰色、保留换行。`test-page.mjs` 源码/渲染断言覆盖。

## 下载中显示跳过自动安装原因（0.31.1）

- `dl_pkg_decide_remote()` 预检判定 `DL_PKG_DECIDE_SKIP`（如「游戏已安装（TITLE_ID）」、
  「非游戏本体（…）」）时写 `t->inst_skip=1` 与 `inst_skip_why`，跳过边下边装/自动安装；
  该原因原先只在 `boot.log` 可见。
- `dl_json()`：当 `state==DL_RUNNING && !t->err[0] && t->inst_skip && t->inst_skip_why[0]`
  时，临时把 `err` 输出为「<inst_skip_why>，已跳过自动安装（仅下载并保留文件）」（局部缓冲，
  不写回 `t->err`、不改状态/持久化）；页面 `taskNode()` 对非完成态显示 `t.err`，因此下载中即可
  看到原因。完成态仍由 worker 写 `t->err` 并按 0.31.0 在队列顶部说明区显示。
- 判定逻辑不变：已有游戏跳过自动安装是设计行为（0.24.0/0.31.0）；来源页之间（夸克/百度/直链）
  共用同一预检与跳过路径，不存在百度单独的边下边装开关。

## 队列顶部进度面板（0.31.0）

- 三页队列底部原来的 `.ext-state` / `.inst-state` / `.res-state` 合并成队列顶部（`#tasks*` 之前）
  的 `.qprog` 面板：`.qprog-text`（16px / 700 粗体）+ `.bar.qprog-bar`（`i.qprog-fill` 宽度百分比）。
- `renderQueueProgress()`（`assets/index.html`）按来源页统一计算显示内容，优先级：
  1. `instCur`（来自 `/api/install/status`，仅 `starting`/`called` 带进度条；`served/total`
     计算百分比，等待拉取或进度未知时 `.indet` 不确定条，边下边装同样走这里）；
  2. 本页 `extracting` 任务（多条用「；」连接，按 `Σex_done / Σex_total` 聚合百分比，`ex_total=0`
     时不确定条）；
  3. 本页 `done/installed` 任务的 `err` 完成说明（按文本去重，无进度条）。
- 安装开始后由 `instCur` 覆盖解压条实现“替换”；安装回到 idle 时 `hideAllInstNotes()` 清空
  `instCur`，若解压仍在自动恢复解压条。PS5 已有游戏跳过自动安装时后端不调 `inst_start_file`，
  `/api/install/status` 保持 idle，因此解压条/完成说明不会被替换成安装条。
- 不改后端接口与字段；`taskNode()` 仍不包含解压进度（CI 约定），失败/暂停等错误原因仍在任务行；
  `renderExtractNotes()` / `renderDoneNotes()` 保留为调用 `renderQueueProgress()` 的入口。
- 0.30.4 的完成说明位置改为该面板内（原 `.note.res-state` 不再存在）。

## 解压提示跟随当前分卷 + 完成说明移到队底（0.30.4）

- **当前分卷**：`split_stream_frontier_locked(dir, me)`（需持 `g_lock`）按逻辑卷序找“已连续下载
  完成到的最新一卷”（`arc_split_ready` 或 `state` 为 `DL_DONE`/`DL_INSTALLED`）。每有一卷下完，
  `split_stream_maybe_start_locked()` 在已有同组 RUNNING 任务分支里把 `job->anchor_id` 从旧卷搬到
  新卷（清旧卷 `arc_extracting/ex_*`，若已有进度则写到新卷）；`adopted=1` 后不搬（显示归收尾任务）。
- **`dl_json()` 取值**：对每个任务先扫 `g_split_stream`，若存在 `used && state==RUNNING && !adopted &&
  anchor_id==t->id` 的流式任务，直接输出该任务的 `ex_done/ex_total` 且 `extracting=true`——刚下完
  的卷 worker 收尾的 `clear_archive_secret()` 会清掉任务字段，直接取 job 状态才不会闪掉/回退首卷。
- **完成说明**：页面三页队列底部新增 `.note.res-state`（与 `.ext-state`/`.inst-state` 同位置；0.31.0 起合并为队列顶部 `.qprog` 面板），
  `renderDoneNotes()` 列出本页 `state` 为 `done`/`installed` 且 `err` 非空的任务说明（按文本去重，
  同组多卷的清理说明只显示一次）；`taskNode()` 只在非 `done`/`installed` 时把 `err` 拼在大小行后
  （失败/取消/暂停原因仍留在任务行）。
- 不变量：helper 协议、流式解压顺序、`split_stream_adopt()` 接管逻辑、任务状态与持久化均不变；
  `anchor_id` 仍由初始首卷赋值（`job->anchor_id = anchor->id;`），之后仅表示“当前显示镜像卷”。

## 分卷解压后保留队列任务（0.30.3）

- 取消原 `arc_split_drop_siblings()`（解压成功时 `memset` 清空同组已完成任务槽并防“已完成但文件
  已删”）；改为 `arc_split_keep_siblings()`：只对同组其它 `DL_DONE` / `DL_INSTALLED` 成员调
  `clear_archive_secret()` 清密码与解压临时字段，`err` 为空时写一句“分卷压缩包已全部解压并清理，
  解压出的文件保留”，**不动** `id` / `state` / `done` / `total` / 队列槽。
- `archive_remove_sources()` 分卷分支仍先删磁盘全部分卷（在 worker 把状态写入 `downloads.txt`
  之后，红线不变），再 `prune_empty_parents()`、`arc_split_keep_siblings(t)`、`save_locked()`。
- 不变量：整组分卷任务持久化在 `downloads.txt`，重启后恢复；分卷文件的删除时机与手动
  「清掉已完成」（`dl_clear_finished`）不变；保留卷的文件已被清理，页面依据 `exists=false`
  显示“重新下载”按钮。

## 下载完成状态显示（0.30.2）

- 新增仅内存字段 `dl_task.dl_finished`（默认 0）：`dl_worker()` 在 `dl_attempt` 返回 0 之后、任何
  解压/安装收尾之前，持 `g_lock` 置 1；`pump_locked()` 启动任务时清 0，worker 落最终状态
  （DL_DONE/DL_INSTALLED/PAUSED/CANCELED/FAILED）时也清 0。
- `dl_json()` 输出 `"dl_done":true|false`（`dl_finished`），表示“下载字节已完成、收尾进行中”。
- 页面 `taskNode()` 计算 `dstate = (t.state === 'running' && t.dl_done) ? 'done' : t.state`，状态
  文案、进度条、按钮可见性都用 `dstate`；分组计数 `done` 与“本页 N 个下载中”也计入/排除
  `running && dl_done`。
- 不变量：后端 `t->state` 仍只在收尾结束后落定，调度/并发槽/续传/持久化逻辑不受影响；解压进度仍
  只在队列下方 `.ext-state` 提示里（任务卡仍不出现 `extracting`）。

## 分卷并发起跑顺序修复（0.30.1）

- `dl_batch_begin()/dl_batch_end()`：`g_pump_hold` 计数（持 `g_lock` 修改），非 0 时
  `pump_locked()` 直接返回；`dl_batch_end()` 归零后调用一次 `pump_locked()` 并 `save_locked()`。
  夸克目录添加（`api_quark_add`）与百度目录添加（`api_baidu_add`）的 `dl_add` / `dl_add_src`
  循环包在 begin/end 之间，使顺序闸门在第一次调度前就能看到整组分卷。
- `pump_locked()` 外层加 `for(;;)`：内层扫完所有任务后只要本趟启动过任务（`started_any`）就
  再扫一趟，直到没有任务可启动；`g_running` 随启动即时累加，不会超并发。解决任务数组顺序
  导致的“靠前被闸门挡住、靠前序卷后启动”时空闲并发槽要等下一事件的问题。
- 顺序闸门逻辑不变；不变量：并发上限、起跑顺序、暂停/等待仍挡后卷均同 0.30.0。

## 分卷组内并发下载（0.30.0）

- `arc_split_stream_gate_locked()` 仍负责启动顺序：按 `order[]`（RAR 1..N；7z/zip.001 末卷再
  1..N-1；WinZip .zip 再 .z01…）扫描，本卷 `t` 之前：
  - 终态成员（DONE/INSTALLED/FAILED/CANCELED/MISSING）跳过、不占名额；
  - 非终态但不是 `DL_RUNNING`（QUEUED/PAUSED 等）→ 返回 1 挡住（保留 0.25.1 等密码/暂停不抢跑）；
  - `DL_RUNNING` 前序卷计入 `ahead`；`ahead >= limit` 返回 1。`limit` 取
    `g_limit[task_src(t)-1]`（来源并发数，最小 1）；到达本卷时 `ahead < limit` 才放行。
- `pump_locked()` 无需改动：任务完成/恢复时照旧调用，下一卷自然满足条件补位。
- 不变量：同组同时运行卷数 ≤ 来源并发上限，起跑顺序与旧版一致；前序卷暂停仍挡住后卷。
  helper 只等每卷完成后的成品文件，先就绪的后续卷不影响解压顺序，也没有并发解压。

## 分片错误提示清理（0.29.1）

- `seg_worker()` 在某片成功完成（置位 `pool->bits`、`pool->part` 清零、`pool->complete++`）的
  同一把 `pool->lock` 内，若 `pool->result == 0 && !pool->abort`，清空 `r->t->err`。
- 只在本次分段尚无失败结果时清：`seg_fetch` 的失败分支照旧写 `t->err`，任务最终失败时文案保留；
  取消/暂停/内存不足等错误也不在成功路径被清掉。
- 目的：分片超时后重试成功不再让 `t->err` 长期残留（页面一直显示“读取超时”）。

## 安全边界（明确写下来，别猜）

- 服务监听 `0.0.0.0`，**没有登录校验**。设计前提是「家用局域网里的可信设备」。
  任何能访问 8520 的设备都可以：加下载任务（可以指定任意目录）、改默认目录、看队列与日志、
  `/api/exit` 关掉服务。放到公网 = 把这台主机交出去。
- 唯一的例外是 `/api/open-ui`：只接受 POST、只认 peer `127.0.0.1`、目标地址由服务端端口拼，
  绝不采用请求里的地址（否则局域网能把浏览器弹到电视上）。
- API 不再回 `Access-Control-Allow-Origin`（0.12.6 去掉）：页面同源，本来就不需要；
  带 `*` 时任意网页都能跨域读队列和签名直链。
- 请求目标长度有上限（`PATH_MAX`），超长直接 404；请求体上限 4 MB。
