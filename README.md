# Pan-DL — PS5 上的夸克 / 百度网盘下载器

一个越狱 PS5 的 **payload**：加载后在主机上跑一个小型 HTTP 服务，用浏览器（主机自带或同一
局域网的手机/电脑）扫码登录夸克网盘或百度网盘、浏览目录、勾选文件或文件夹，下载到主机磁盘。
产物是**单个 ELF**，没有安装包、没有依赖、没有 zip。

- 当前版本：**0.30.3**（版本演进见 [CHANGELOG.md](CHANGELOG.md)）
- 形态：`Pan-DL_v0.30.3.elf`（内嵌压缩的 wfm-7zip-helper，体积约 1.6–1.8 MB；其中 ~200 KB 是根证书库）
- 获取：[Releases](https://github.com/zhengyuechushi/pan-dl/releases) 直接下这个文件；
  自己编译的产物在 Actions 的 artifacts 里；本机编译的 ELF 归档在 `dist/elf/`
  （当前版本在 `dist/elf/`，历史版本在 `dist/elf/history/`，`dist/` 不入库）
- 主屏幕图标：由 payload 自己注册，点图标直接开控制页

## 一分钟装机

1. **加载**：Payload Manager 导入，或 `nc <PS5-IP> 9021 < Pan-DL_v0.30.3.elf`；
2. **看通知**：屏幕右上出现 `Pan-DL v0.30.3 (c) zhengyuechushi` 和 `http://<PS5-IP>:8520` —— 出现即服务已就绪；
3. **点图标**：退回主屏幕等 2~3 秒，出现「Pan-DL 网盘下载」；点它，系统自己打开控制页。
   图标没出来也不影响使用，浏览器手输 `http://<PS5-IP>:8520` 一样。

**固件支持（0.23.0 起）**：构建改用 ps5-payload-sdk 提交 `dfcd88c5` 从源码编译，`crt` 的固件偏移表
已含 14.00–14.42（旧版 v0.43 只认到 13.60，在 14.xx 上启动即返回 `-ENOSYS` 退出，所以 0.22.3 及更早
不支持 14.xx）。14.42 目前只做了构建级适配（与 ps5-web-file-manager v1.18 同一套 SDK 偏移），
尚未真机验证：需要该固件上可用的越狱链与 elfldr（9021 加载），解压 helper 也要换成用新 SDK 重编的
`wfm-7zip-helper.elf`（WFM v26.06-1 及以后），否则 helper 在 14.xx 上同样起不来（Pan-DL 会回退
内置解压）。

详细的实机验收步骤（含每条失败现象怎么读）在 [docs/verification.md](docs/verification.md)。

## 能做什么

**登录**：夸克与百度都支持扫码（默认）或粘贴 Cookie（四种粘法都认：裸值 / `Cookie:` 整行 /
整块请求头 / `Copy as cURL`）。会话分别存在 `/data/pan-dl/quark-cookie.txt` +
`quark-account.txt` 与 `/data/pan-dl/baidu-cookie.txt` + `baidu-account.txt`。夸克接口实测
记录见 [docs/quark-api.md](docs/quark-api.md)。

**浏览与下载**：

- 面包屑导航；勾选文件或整个文件夹；单次上限 2000 个文件、递归 32 层；
- **一行只有一个动作**：点目录行是勾选它，进目录要点该行右边的「进入」；
  勾选只属于当前这一层，进出目录会清空（不会把上一层看不见的勾选一起提交）；
- 文件夹按网盘层级还原到本地目录树，不是平铺；
- 队列可暂停 / 继续 / 取消 / 重试，每个文件和每个文件夹都有实时速度，文件夹分组可折叠；
- **全部暂停 / 全部继续 / 全部取消**：一颗按钮随状态切换（本页没有在动的任务时变「继续」），
  「全部取消」要连点两下确认（会删 `.part`）；两者都只作用于本页那一半；
- **队列只有一份，页面按来源分开**：夸克网盘、百度网盘、直链下载各管各的（`src` 三种取值）；
- **并发上限各来源独立**（夸克/直链默认 2 个，百度默认 1 个）：网盘排 40 个文件时，直链那边照样能立刻开下自己的 2 个。
- **百度单文件连接数可调**（0.18.2）：百度下载队列「并发」旁新增「连接数量」，默认 **8**、范围 **1–16**，
  存在 `settings.txt` 的 `bd_conns=`；只影响百度任务的分片连接数，夸克/直链仍固定 8。
- **保存路径只有一个入口（0.28.2）**：夸克 / 百度 / 直链三页原本各有一份「保存到（绝对路径）」输入框，现统一移到状态页「保存位置」卡片，夹在「安装方式」与「待机」之间；三个来源入队都读这一个路径，改完点「记住这个目录」写入 `settings.txt`。
- **待机休眠模式**（0.19.0，0.22.2 扩展，0.22.3 调整保活策略）：状态页「待机」卡片的「待机休眠模式」
  下拉有三档：**自动（有任务时保持）**（默认）、**永不休眠**、**关闭**。
  - **自动**：有任务/安装时仍防止主机进入深度睡眠，但**不再用 `PowerTick` 把主机钉在 1000 亮屏**。
    安全盘（`/data`、M.2）上的下载/解压/安装进行时不阻止系统自动待机：系统待机计时到点（游玩
    20 分钟 / 媒体 1 小时等）自动进入 500（息屏、低功耗），Pan-DL 续 `RequestToKeepMainOnStandby`
    把主机保持在 500 继续任务，全部完成后停止续期（有保活残留时实测约 1 分钟后落入 300；无任何保活时
    系统自行待机 `1000 -> 500` 后约 10 秒落入 300）。也可随时手动按电源键进入
    500。存在 USB 等非安全盘的 RUNNING 任务时仍 `PowerTick` 保持 1000（否则进 500 会被守卫暂停）；
    手动待机时 USB 任务先暂停并关闭文件，唤醒后自动续传（解压半成品自动重新解压）；已交给安装器的
    USB 任务不暂停，保活到安装拉取结束。
  - **等待密码/覆盖确认时也保持在线（0.24.1）**：压缩包预检提示「压缩包已加密，请输入密码」或解压
    遇同名文件等「确认覆盖」时，任务处于暂停等输入状态；自动模式下这段时间继续续
    `RequestToKeepMainOnStandby`，主机停在 500（息屏、低功耗、页面可访问），直到输入密码/确认覆盖
    （任务继续）或取消/清掉任务。此前这段等待被当成「没有任务」，续期一停约 1 分钟主机就落 300 断网，
    页面来不及提交密码。模式「关闭」不因等待输入保活（保持原语义）；手动暂停不算等待输入，不保活。
  - **永不休眠**：没有任务也不落 300；系统自动待机（或手动待机）到 500 后一直保持在线（有 USB 任务时
    仍保持 1000）。
  - **关闭**：不请求保持，按系统默认休眠（有任务/安装时仍沿用旧行为 `PowerTick`，手动/自动待机后落 300）。
  需要 PS5 设置里打开「保持网络连接」；固件不支持保持接口时自动按关闭处理。
- **安装方式与存储模式压缩包**（0.20.0 引入，0.22.0 改为两种模式）：安装方式为「自动选择」与
  「先下后装」二选一（也可都不勾选，此时不自动安装并隐藏「省空间」）。**自动选择**时 `.pkg` 与
  单卷、未加密、非固实、pkg 为存储模式（m0）的 `.rar` / `.zip` 走边下边装，**先下后装**时这类
  文件先完整下载再安装；其它压缩包在两种模式下都是下载 → 解压 → 删原压缩包 → 安装最大 pkg。
  **是否删除原文件只由「省空间」决定**：勾选时 `.pkg`、单卷存储模式压缩包、压缩包解出的最大 pkg
  在安装数据拉完后删除，未勾选时保留。压缩模式（RAR m1–m5 / ZIP Deflate）、加密、分卷压缩包
  仍完整下载后由 `wfm-7zip-helper` 解压再安装。详见下方「安装方式」矩阵。
- **只自动安装游戏本体（0.24.0）**：自动安装前按 ps5upload 的 `pkg_info_kind` 方式解析包内元数据
  判定类型——PS4 读 `PARAM.SFO` 的 `CATEGORY`（`gd`=本体、`gp/dp`=补丁、`ac`=DLC、`gde/gda/gdc`=应用），
  PS5 finalized 包（`\x7FFIH`）看头部 `type` / `content_flags`，PS5 增量补丁（`\x7FLIH`）一律算补丁。
  **只有基本游戏本体才自动安装**：补丁/更新包、DLC、应用、主题与无法识别类型的 pkg 一律**跳过
  自动安装**（不发起边下边装，下载完成后也不调用安装器），按普通文件下载完成；未解压的（普通 `.pkg`
  或单卷存储模式直装包）保留下载文件/原压缩包，压缩包解压后才知道类型的仍照常解压，**解压成功后
  在任务状态落盘后删除原压缩包/分卷，保留解压出的 pkg 与其它解压产物**，只是不启动安装。任务状态显示
  「非游戏本体（补丁包），已跳过自动安装，下载文件保留」或「…，解压出的安装包保留」等；基本游戏本体
  若已安装同样跳过，显示「游戏已安装（TITLE_ID），已跳过自动安装，下载文件保留」/「解压出的安装包
  保留」。未安装的游戏本体照常自动安装。已安装判定看 `/user/app/<TITLE_ID>`（外置盘
  `/mnt/ext0|ext1/app/<TITLE_ID>`）里的 `app.json` / `app.pkg`（PS5 PKG 安装）或 `eboot.bin` /
  `sce_sys/param.*`（PS4 / 文件夹安装），空目录不算；0.24.0 修复了 PS5 PKG 安装的游戏因没有
  `eboot.bin` 而被误判成未安装、重下又触发安装的问题。
  **0.28.3 修复直接下载 `.pkg` 时已安装漏判**：TITLE_ID 除 `PARAM.SFO` 外也读 `param.json` 的
  `titleId`（PS5 包 SFO 未写 TITLE_ID 或远程读 SFO 失败时）；远程预检解析出本体却取不到 TITLE_ID 时
  不再当作未安装直接边下边装/省空间，而是延后到下载完成后本地读盘判定；预检结果（跳过/延后/继续）
  都写入 `boot.log`。
  **0.29.0 夸克低速自动换链续传**（issue #2）：夸克 CDN 按签名直链限速、一个任务从头到尾
  只用一条直链时，分片下载层的低速监测（预热 20 秒后，10 秒滑动窗口均速连续 20 秒低于
  300 KB/s，或低于峰值 25%）会自动重取一条新直链、带着同一张分片位图续传，**不中断边下边装
  与省空间安装会话**；每任务换链间隔 ≥ 60 秒、30 分钟最多 6 次、连续 2 次无效停 10 分钟、全局
  至少隔 10 秒以控制风控；换链前后均速写 `boot.log`；`settings.txt` 里 `q_relink=0` 可关闭。
  **0.29.1 清掉残留的超时提示**：分片重试成功、真正推进后清空任务上残留的 `t->err`，页面不再一直
  挂着“读取超时”误导用户；真正的失败提示保留。
  **0.30.0 分卷组内并发下载**：同一分卷组在「自动选择/边下边装」下不再强制同时只下一卷——按该来源
  并发数（默认 2）同时下载多卷，但**起跑顺序仍强制**（RAR 1..N；7z/.zip.001 先末卷再 1..N-1；
  WinZip 先 `.zip` 再 `.z01…`），前序卷排队/暂停仍挡住后卷；流式解压顺序与边下边解流程不变。
  **0.30.1 修起跑顺序**：一次添加整组分卷时改为全部入队后再统一调度（夸克/百度目录添加走批量
  入队），同一趟调度里补满并发槽——不会再因为目录列举顺序或任务数组顺序让后卷抢先起跑，
  也不会出现并发 2 却只起 1 卷；顺序闸门规则不变。
  **0.30.2 下载完成即显示已完成**：解压/安装收尾期间任务行不再一直显示“下载中”——下载字节
  一完成该行就按“已完成”显示（列表新增 `dl_done`），解压/安装进度仍在队列下方的提示里；
  任务内部状态、续传、调度与持久化都不变。
  **0.30.3 分卷解压后保留整组队列**：分卷全部解压完成后不再把同组其它卷从队列移除，
  整组分卷任务都保留为已完成（分卷文件仍按原逻辑清理，解压出的安装包/文件保留）；
  需要清理时可以手动点「清掉已完成」。

**下载引擎**：

- **夸克网盘 / 直链**：恢复到 0.12.8 的下载几何——`ftruncate` 预分配 `<名字>.part`，
  **固定 8 个 worker 线程**（启动时创建一次，循环从共享队列领取 32 MiB 分片，≥64 MiB 才分段），
  文件再大线程数也恒为 8；完成且文件长度核对后改名。
  旧实现是「每片创建一个线程、全部跑完才 join」，4 MiB 分片下 4 GiB 文件累积约 500 条线程后
  `pthread_create` 失败（报「无法创建分片线程」），32 MiB 分片只是把这个上限推迟到约 16 GB；固定线程池彻底去掉这个限制。
  续传仍靠 `<名字>.part.map` 位图（每片一位 + 未完成片的片内偏移）：暂停后继续只补没写完的部分，
  正常下完或取消时连同 `.part` 一起删除。保留位图是因为 0.12.8 原文的续传本身会退化成假完成/重新下载。
- **百度网盘**：大文件（≥ 64 MiB）与夸克/直链共用分片引擎，**单文件连接数默认 8、页面可调 1–16**
  （百度下载队列「连接数量」，`settings.txt` 的 `bd_conns=`）、32 MiB 分片、`.part.map` 位图续传；
  分片遇 CDN 403/412 自动换新直链续传（最多 3 次），整个连接池仍被拒时保留连续前缀降回单连接继续下完；
  小文件仍走单连接。开始前按路径换新直链，只有黑名单码（31119/31329）才判永久失败，
  其余自动换链重试（最多 6 次）；失败的响应体与 `error_code` 记进日志；
  若 `filemetas` 直链在某个网络上反复被 CDN 以 `31362 sign error` 拒绝（PC 上实测过），
  自动回退到 Cookie 鉴权的经典 PCS 入口（`method=download` → 跟随 302 到 `*.baidupcs.com` 边缘），
  探测通过后本次运行内后续百度任务直接走经典通道；经典通道也被拒时退回 `filemetas`；
- 直链懒加载：队列只存 fid / 路径，下载开始才换链，排多后都不会 412；重试/重新下载都会换新链；
- 同名文件已存在则跳过；剩余空间 < 64 MB 在开始前就报错。

**安装方式**：

- 安装方式为 `自动选择`（`stream`，默认开）与 `先下后装`（`inst_after`，默认关）二选一：勾选一个
  自动取消另一个；也可以都不勾选（不自动安装，页面隐藏 `省空间`，后端同时清掉 `trim`）。
- **安装方式 × 省空间矩阵（0.22.0）**：`省空间` 只决定安装完成后是否删除原文件（0.24.2 起首次
  使用默认勾选，已有 `settings.txt` 按其保存值沿用；取消后再勾选需 6 秒内二次确认）；不勾选时
  保留原文件：

  | 安装方式 | 文件 | 省空间关 | 省空间开 |
  |---|---|---|---|
  | 自动选择 | `.pkg/.fpkg` | 边下边装（≥64 MiB 且支持 Range），保留 pkg | 分块边下边装，安装数据拉完后删除 pkg、不保留 |
  | 自动选择 | 单卷存储模式压缩包 | 偏移映射边下边装，保留原压缩包 | 偏移映射边下边装，安装数据拉完后删除原压缩包 |
  | 自动选择 | 其它压缩包（压缩模式/加密/分卷） | 下载 → 解压 → 删原压缩包 → 安装最大 pkg（保留最大 pkg） | 同上，安装后删最大 pkg |
  | 先下后装 | `.pkg/.fpkg` | 完整下载 → 安装，保留 pkg | 完整下载 → 安装 → 安装后删 pkg |
  | 先下后装 | 单卷存储模式压缩包 | 完整下载 → 偏移映射直装内嵌 pkg，保留压缩包 | 完整下载 → 偏移映射直装 → 安装后删压缩包 |
  | 先下后装 | 其它压缩包（压缩模式/加密/分卷） | 下载 → 解压 → 删原压缩包 → 安装最大 pkg（保留最大 pkg） | 同上，安装后删最大 pkg |
  | 都不勾选 | 所有文件 | 只下载，不解压不安装 | （隐藏，按关闭处理） |

  `.pkg` 与单卷存储模式压缩包不足 64 MiB 或服务端不支持 Range 时无法分片边下边装，按「先下后装」
  处理（两种模式都一样）。
- **压缩包自动安装流程**：任一安装方式勾选后，除下文「单卷存储模式」命中外，`.zip` / 非分卷 `.rar`
  **一律先完整下载，再全量解压**。下载前通过 Range 预检包内解压后最大的 `.pkg/.fpkg`——**0.24.0 起
  包内没有 pkg 时按普通文件正常下载**（不解压、不自动安装，原压缩包保留；以前会暂停且点「继续」又
  被暂停）；同时按「剩余压缩包 + 全部解压产物总大小 + 余量」一次性检查磁盘峰值，
  不足在下载前直接失败并给出所需空间（ZIP 按条目表累计，RAR 按全包扫描累计）。预检通过后走普通下载
  （多连接分片，支持断点续传）完整落盘压缩包；下载完成后在压缩包同目录全量解压出**全部文件**
  （其它小 pkg、普通文件，保留包内相对目录结构），再安装最大 pkg（解压由 `wfm-7zip-helper` 优先
  完成，缺失时回退内置解压）。**0.24.0 起原压缩包改在任务状态（已安装）写入 `downloads.txt` 之后才
  删除**：以前是「解压成功 → 删原包 → 存状态」，恰在这中间断电重启后任务还在队列里、原包却没了，
  只能重新下载整包；现在最坏只是崩在删除前、留下原压缩包（不会重下）。最大 pkg 安装完成后：勾选
  「省空间：原文件不保留」时删除该最大 pkg，未勾选时保留最大 pkg（与 `.pkg` 安装后一致）；其它小 pkg
  与其它类型文件始终保留。**解压期间在队列最下面（与安装提示同一位置）显示「解压（文件名）：解压中 xx% ·
  已解压 / 总量」**（helper 的 PROGRESS 事件、内置回退解压按条目累计；总量未知时显示「解压中…」），
  不占压缩包任务卡；不再看不出后台在干什么。
  非分卷的 RAR5 字典超过 2048 MiB（内置 libarchive 已放宽到 2 GiB 窗口）在预检阶段明确暂停，不白下整包；
  路径穿越条目（`../` 等）会被忽略；
- **单卷存储模式压缩包（0.20.0 起；0.22.0 改为按安装方式决定边下边装/先下后装）**：预检发现是单卷、
  未加密、非固实、`method == 0` 且 pkg 完整连续存放（`pack_size == pkg_size`、
  `data_off + pkg_size <= 压缩包大小`）时，不走解压器，直接以偏移映射把 pkg 坐标平移到压缩包内 pkg
  数据起点（不落盘解压产物，磁盘只需放得下压缩包）：
  - **自动选择 + 压缩包 ≥ 64 MiB 且支持 Range**：分片边下边装（尾部 3 片优先，PS5 要的包尾元数据
    直接命中分片），下载完成后压缩包保留到 PS5 把 pkg 拉完；省空间开启时安装数据拉完后删除原压缩包
    （任务转「已安装」且不保留原文件），未开启时保留原压缩包。若安装器没接管或中途放弃（如忙/超时），
    保留的压缩包自动转 `wfm-7zip-helper` 解压安装，不重下。
  - **先下后装（或压缩包较小/服务端不支持 Range）**：先完整下载压缩包（支持断点续传），下载完成后
    由 worker 直接用同一偏移映射发起安装（不调用 helper 解压）；省空间开启时安装数据拉完后删除原
    压缩包，未开启时保留。
  压缩模式（RAR m1–m5 / ZIP Deflate）、加密、分卷的压缩包不走这条路；原 0.17.x 的压缩模式顺序
  流式解压（Path B）已删除接入（其“解压要等尾部、安装与下载几乎不重叠”，收益有限而风险高）；
- **分卷压缩包（0.17.8，下载前预检 0.17.9）**：`.partNN.rar`、旧式 `.rar + .rNN`、`.7z.001` 等 `.NNN`
  也走压缩包自动安装流程（任一安装方式勾选即启用，两种模式处理一致）。下载前先检查队列中同组分卷是否连续齐全，不齐则暂停并提示缺少第几卷；
  齐全后先做下载前头部预检（0.17.9：RAR 分卷用 HTTP Range 读当前卷头，识别头/文件名加密或任一加密条目；
  带密码且尚未输入时整组暂停并弹出密码输入框，输入一次同步到同组全部分卷后再开始下载；普通卷记录本卷
  pkg 头信息）。**0.24.0 起分卷下载前还做整组峰值空间预检**：先用 Range 把每组各卷的直链与大小取齐，
  逐卷扫 RAR 文件头累计解压产物（跨卷条目只计末段，中间段不重复算），按「剩余分卷 + 全部解压产物 +
  32 MiB」核对下载目录可用空间；不足则整组暂停并提示约需/可用空间（保留 `.part`），腾出空间后在任意
  一卷点「继续」即整组重新排队并复查。RAR 分卷里加密条目、以及 `.7z.001`/`.zip.001` 等非 RAR 分卷的
  解压产物不计入预检（日志会注明），极端情况下仍可能到解压阶段才报空间不足。预检通过后完整下载，
  下载完成后调用 `wfm-7zip-helper` 从首卷整体解压，成功后删除全部分卷并安装最大 pkg。**0.25.0 起 RAR 分卷与 7z（`.7z.001`）分卷支持边下边解**：同组卷按序下载（RAR 1..N，7z 先末卷再 1..N-1），首卷（7z 还要等末卷）就绪即起后台线程调用新版 helper 的 `EXTRACT_STREAM`，缺下一卷时 helper 阻塞等待它出现，下载与解压重叠；全部卷下完后由收尾任务接管结果（失败、旧版 helper 或取消时回退普通整包解压；下载暂停不取消流式解压，见下方 0.28.0）。7z 的流式解压依赖预检阶段记录的 1..N 各卷远端大小。**0.25.1 起还支持 WinZip 分卷 ZIP（`.z01/.z02…` + 末卷 `.zip`）**：同组卷齐全后整组下载，完成后由 helper 从末卷 `.zip` 打开整组解压（不流式，先下完再解）；顺序闸门在前序卷暂停（等密码/用户暂停）时也挡住后卷，流式解压的密码/覆盖确认从整个分卷组取（修掉末卷反复要密码）。**0.25.2 起**后台流式解压的进度会镜像到首卷任务（页面底部「解压中 xx%」在边下边解期间就显示，不再等到最后一卷下完），同时修掉 helper 等卷超时计时溢出导致 `archive_missing_volume` 提前退出的问题（需重编内嵌 helper）。**0.26.0 起**分卷 ZIP 也边下边解：WinZip 分卷 `.z01…+.zip` 与数字分卷 `.zip.001` 都先下末卷（`.zip`/`.00N`，helper 打开要先读中央目录/末尾目录）再按 1..N 顺序下，helper 新增 7-Zip 多卷 ZIP 的惰性卷流与 `.zip.001` 联合流 ZIP 支持；并在下载开始前用 Range 预检末卷中央目录判断是否加密，加密分卷 ZIP 第一阶段就暂停要求输入密码（与 RAR 分卷预检一致，不再等全部下完才弹密码）。**0.27.0 起** helper 只使用内嵌镜像（不再扫描 `/data/wfm` 等其它路径）：已在运行的原版/旧版 helper 没有流式能力位时，释放并加载内嵌 helper 替换它（新进程同名终止旧进程并接管 socket），之后分卷也可边下边解。**0.28.0 起**分卷流式解压遇到下载暂停时保持等待、不再取消：暂停任意一卷只停下载，解压进度继续显示并等待缺卷恢复；只有单个取消/全部取消，或 Pan-DL 进程消失（helper 检测到与 Pan-DL 的连接断开）才结束解压；helper 等卷不再设 1 小时上限（传 `0xFFFFFFFF` 表示不超时）。**0.28.1 起** helper 的替换/拉起每个 Pan-DL 进程只做一次，且必须等新进程真正接管 socket（inode 变化且 PING 通）才返回，修掉内嵌 helper 未重编（缺 0.28 能力位）时反复拉起新进程杀掉在途流式解压（`helper_disconnected`、`.wfm-part-*` 残留）的问题；内嵌镜像能力位不全时 `boot.log` 写警告；helper 解压前会清理目标根目录里其它进程遗留的 `.wfm-part-*`。**0.30.0 起**同组卷按上述起跑顺序可同时下载多卷（最多为该来源并发数），前序卷暂停仍挡住后卷，流式解压顺序不变；**0.30.1 起**一次添加整组卷时先全部入队再统一调度，避免先入队的卷抢跑。分卷不做整包
  pkg 本地扫描（条目跨卷）；`.7z.001` / `.zip.001` 暂无头部格式预检，密码在 helper 解压阶段输入。同组
  任务同一时间只解压一次；解压成功后整组分卷任务仍保留在队列（均显示已完成，分卷文件按原逻辑清理），
  解压期间同样在队列最下面显示「解压中 xx%」。
- **wfm-7zip-helper（0.17.6 接入，0.25.0 内嵌流式版，0.27.0 起只用内嵌镜像，0.28.0 等卷不超时/断连取消，0.28.1 替换只一次并等新进程接管/清理遗留临时文件）**：压缩包本地解压优先调用 `wfm-7zip-helper`
  （`/system_tmp/wfm-7zip-helper.sock`，协议 `W7HP` 大端帧 / 20 字节帧头）。**0.27.0 起 Pan-DL 只使用构建时内嵌的 helper
  镜像**（raw deflate 压缩在 ELF 内，运行时解到 `/data/pan-dl/wfm-7zip-helper.elf`，再经本机 ELF loader
  `127.0.0.1:9021` 启动，5 秒内等待 PING/PONG 就绪）；不再扫描 `/data/wfm`、Payload Manager、etaHEN 等其它 helper 路径。
  已有 helper 在跑时先用 `QUERY_CAPS` 查询：带流式等卷能力位（0.25.0+ 内嵌版）直接复用；没有能力位的原版/旧版 helper
  会被释放出的内嵌镜像替换（新 helper 启动时按同名进程规则 SIGKILL 旧进程并接管固定 socket；若替换启动失败但旧 helper
  仍能应答则退回继续用它）。注意：手动启动原版 helper、或其它应用（如 web 文件管理器）启动原版 helper 后，原版会接管
  socket（Pan-DL 内嵌的解压进程随之被替换，磁盘上的 `/data/pan-dl/wfm-7zip-helper.elf` 不受影响）；下次 Pan-DL 解压时
  检测到它没有流式能力位会再换回内嵌版。自动拉起依赖本机 `127.0.0.1:9021` 的 ELF loader（新漏洞链的 loader 只监听
  本机回环，**不能用电脑测 PS5 局域网 IP 的 9021 来判断**）；本机没有 loader 时若已有可应答的 helper 则直接复用它
  （无流式能力时退回整包解压）。连上 socket 但无有效 PONG 时不重启，避免打断正在解压的任务。helper 缺失、无法启动或
  通信失败时回退内置 `zip_extract_local` / `rar_extract_local`；需要 helper 的加密包或非存储/Deflate ZIP 则提示需要 helper。
  加密 ZIP/RAR 在预检阶段弹出密码输入框，密码只在内存中传递，不落盘、不写日志，提交后任务自动重新排队继续（已下载的
  压缩包保留，不重下）；密码错误时再次弹出输入框。解压目录已有同名文件时任务暂停，任务卡出现「确认覆盖」按钮，确认后带
  `overwrite=1` 重试；预检与磁盘峰值检查仍按「剩余压缩包 + 全部解压产物 + 32 MiB」核对（ZIP 加密/非常规压缩条目在
  helper 路径下也计入）。
- 面板三个开关：`自动选择`（`stream`，默认开）、`先下后装`（`inst_after`，默认关）、
  `省空间`（`trim`，0.24.2 起首次使用默认开；两种安装方式都未选时整行隐藏；已有 `settings.txt`
  沿用保存值）。前两项并排在同一行（勾选一项时
  另一项变暗但仍可点击切换），共用下方的同一条提示
  （都不选：「未选中：不自动安装，文件只下载不安装」；自动选择：「已开启：pkg 和单卷存储压缩包
  边下边装，其它压缩包解压后安装最大pkg」；先下后装：「已开启：pkg 和单卷存储压缩包先下后装，
  其它压缩包解压后安装最大pkg」），省空间的提示放在其开关正下方（勾选：「已开启：安装后删除
  原文件（pkg/单卷存储压缩包/包内最大pkg）」）；卡片底部另有两行黄色小字：
  「1、已内置wfm-7zip-helper（分卷支持边下边解）」与「2、只安装游戏本体pkg，更新补丁、dlc建议手动安装」；
- **边下边装：单个压缩包**（`stream_rar`）的独立开关已在 **0.18.0 下线**，0.20.0 起只保留
  压缩包预检里的存储模式自动分流（不设开关、无压缩模式流式解压），0.22.0 起按安装方式分流：
  `自动选择` 时单卷存储模式包边下边装，`先下后装` 时完整下载后偏移映射直装；是否删除原压缩包
  由 `省空间` 决定；
  `stream_rar` 设置读写与旧 `dl_rar_attempt` 已移除（`rar_stream_run`/`zip_stream_run`
  等）保留在源码中备用，详见 CHANGELOG 0.18.0。

**设置**：默认保存目录（默认 `/data/homebrew/Pandownload`，旧 `Quarkdownload` 目录与旧目录
`/data/homebrew` 的队列在升级时自动迁移）、三个来源各自的并发数、百度单文件连接数（`bd_conns=`）、
待机休眠模式（`standby=`，1 自动、2 永不休眠、0 关闭，默认 1），都写进 `settings.txt`，重启保留。

## 页面与接口

端口 **8520**（被占则向后找，最多 32 个；主屏幕条目里的地址会自动跟着改）。

| 方法 | 路径 | 作用 |
|---|---|---|
| GET | `/` | 控制页 |
| GET | `/api/health` | 存活 |
| GET | `/api/diag` | 诊断；浏览器看网页版，脚本拿 JSON（`?format=json`）/ `.txt` |
| GET | `/api/log` | `boot.log` 原文（页面「日志」页签） |
| GET | `/api/net/selftest?url=` | 网络自检：DNS / TCP / TLS / 证书 / HTTP 每一步与耗时 |
| GET | `/api/dl/list` | 队列快照（`src` 标明 drive/link，`limit_*` 与 `running_*` 分来源；`extracting`/`ex_done`/`ex_total` 为 0.24.0 解压进度） |
| POST | `/api/dl/add` | 表单 `url=`（可多行）`&dir=` `&name=` |
| POST | `/api/dl/cancel?id=` | 取消一个（`id=all` 全部） |
| POST | `/api/dl/pause?id=` | 暂停（保留 `.part`） |
| POST | `/api/dl/resume?id=` | 继续（从断点） |
| POST | `/api/dl/retry?id=` | 终态任务重新排队（会换新直链） |
| POST | `/api/dl/clear?src=` | 清掉已结束任务；`drive` / `link` 只清一半 |
| GET/POST | `/api/settings` | 目录、并发、百度连接数与待机休眠模式。POST 的 `dir` / `limit` / `bd_conns` / `standby` 都可选，`limit` 用 `src=drive\|link\|baidu` 指明哪一份；队列 JSON 另带 `standby` / `power_state` / `power_keep` / `power_supported` |
| GET | `/api/fs/list?path=` | 列目录（最多 200 条，`truncated` 标记截断） |
| GET | `/api/quark/qr` `status` `list` `probe` | 扫码取图、会话状态、目录列表、原始 JSON |
| POST | `/api/quark/login` `logout` `add` | 粘贴 Cookie 登录、退出、把勾选项入队 |
| GET | `/api/baidu/qr` `qr.png` `status` `list` `probe` | 百度扫码取图、会话状态、目录列表、原始 JSON |
| POST | `/api/baidu/login` `logout` `add` | 粘贴 Cookie 登录、退出、把勾选项入队 |
| POST | `/api/open-ui` | 让主机浏览器打开控制页（**只认 127.0.0.1**） |
| POST | `/api/exit` | 进程自己退出，重新加载 ELF 即可再起 |

## 项目结构

```
pan-dl/
├── src/                    纯 C，约 1.2 万行；除 MHD 与 mbedTLS 外无第三方依赖
│   ├── main.c              启动顺序、选端口、回收旧实例
│   ├── websrv.c            MHD 封装、accept 循环、请求体收集（4 MB 上限）
│   ├── api.c               全部 /api/*、表单解析、诊断页
│   ├── dl.c                队列、并发槽、暂停/取消、分段下载、落盘
│   ├── quark.c             夸克接口（扫码、目录、换直链）、会话持久化
│   ├── baidu.c  bdqrb.c    百度接口（扫码取图、轮询换票、目录、按路径取直链）、二维码编码
│   ├── net.c               socket、自解析 DNS、TLS 会话与证书信息
│   ├── httpc.c             HTTP 客户端（Range / 重定向 / chunked）
│   ├── json.c  cookie.c    极简 JSON 与 cookie jar
│   ├── asset.c             内存资源表（页面从内存出，不碰文件系统）
│   ├── power.c             待机保活线程（电源状态、PowerTick、保持续期）与唤醒守卫
│   ├── storage.c           存储分类与 M.2 映射（/mnt/ext1 读写走 /mnt/original_m2）
│   ├── launcher.c          主屏幕条目注册（后台线程）
│   ├── boot.c  build.h     boot.log（按加载分段、只留最近 4 次）与程序名/进程名
│   └── notify.c  kern.c  shell.c   platform 层
├── assets/                 index.html、qrcode.js、icon0.png（主屏图标兼 favicon）、icon1.png（源图）、param.json、ca.pem
├── tools/                  test-stage2.sh / test-resume.sh / test-bootlog.sh、test-page.mjs、mockdl.py、C 单测
├── ps5/                    Dockerfile + build.sh（唯一的正式构建入口）
├── docs/                   设计说明、接口事实、验证手册、归档
├── .github/workflows/      build-elf.yml —— 构建与全部测试都在这里
├── Makefile                版本号（APP_VERSION）与两套目标（PS5 / Linux host）
├── dist/                   最近一次构建的产物（不进 git）
└── CHANGELOG.md  README.md  LICENSE  NOTICE.md
```

## 构建

正式构建只能走 GitHub Actions —— PS5 SDK 只在 Linux 上，且需要 Docker：

```bash
bash ps5/build.sh          # 产物 Pan-DL_v<版本>.elf，无其他副产品
```

镜像里做三件事：从提交 `dfcd88c5` 源码编译 ps5-payload-sdk（含 14.00–14.42 启动偏移；上游 v0.43/v0.50 均不含 14.40/14.42）、交叉编译 libmicrohttpd、交叉编译 mbedTLS 2.28.8。
`push` 会自动触发 CI，产物在对应 run 的 artifacts 里；发版时附到 Release 上。

在 Linux 上跑同一份代码（CI 就是这么测的）：

```bash
MBEDTLS_PREFIX=$HOME/mbedtls MBEDTLS_CC=cc MBEDTLS_AR=ar MBEDTLS_RANLIB=ranlib \
  bash install-mbedtls.sh
make linux BUILD_ID=smoke TLS_PREFIX=$HOME/mbedtls
bash tools/test-stage2.sh
bash tools/test-resume.sh     # 真起服务、暂停/继续、断言只补未完成的片
bash tools/test-bootlog.sh    # 日志分段与最早 4 次裁剪
```

只改页面时，本地就能跑一部分测试，不必等构建：

```bash
node tools/test-page.mjs   # 用 stub DOM 跑 assets/index.html 的交互
```

**版本号只有一处**：`Makefile` 的 `APP_VERSION`。页面里的 `PAGE_V` 必须与它一致，
CI 会比对，不一致直接失败。

## 测试与 CI

顺序是「编译 → 静态断言 → 起服务器跑真实请求 → 引擎测试 → 单测」，任一失败即阻断：

| 步骤 | 覆盖 |
|---|---|
| Verify ELF shape | 体积、`.incbin` 资源、无遗留磁贴代码 |
| Home-screen entry payload | `param.json` 的 titleId / deeplinkUri / 分类 |
| Home-screen entry is registered at runtime | 启动顺序（通知必须在注册之前），禁止同步注册复活 |
| Default download directory | 默认目录、旧值迁移、页面 placeholder 一致 |
| Download directory is checked by writing into it | 探针文件判断，不用 `access(W_OK)` |
| Pause and cancel are distinct | 暂停保留 `.part`、取消删除 |
| Big files download over parallel ranges | 32 MiB × 8 连接分段；百度大文件同引擎，连接数默认 8 可调 1–16 + 换链/单连接降级 |
| Pause and continue | 32 MiB 分片 + 位图记片内偏移；暂停不截断、续传不重下 |
| Cancel cleans partial files | 运行中/已暂停/刚入队即取消：`.part` 与 `.part.map` 都删净 |
| Boot log keeps the newest loads | 日志按加载分段、只留最近 4 次、每行可读时间 |
| Baidu is a third source / Baidu scan login is its own path | 百度槽位、扫码认票据、按路径取直链 |
| Links are minted lazily | 队列里没有预签直链 |
| Page behaviour / Direct-link pane layout | 页面交互与按钮位置（stub DOM） |
| Standby keep | 三个 SysAbi 符号、默认自动、待机守卫与 USB 暂停恢复、安装保活、M.2 映射、唤醒监听自愈 |
| Store-mode archive streaming | 仅存储模式单卷走 Path A 偏移映射；无 Path B/stream_rar 开关；压缩/加密/分卷完整下载后 helper 解压 |
| Queue is one list, two views | 两页分视图、并发按来源分预算、`?src=` 清一半 |
| Endpoints and clean exit | 真实 HTTP 全链路：诊断、页面、超长路径 404、无 CORS、干净退出 |
| Download engine and TLS | 明文 / TLS / 坏证书三个本地服务器：续传、chunked、逐字节一致 |
| JSON parser / Cookie paste / Log on failure | 单测 |

## 安全边界（务必读）

服务监听 `0.0.0.0`，**没有登录校验**：任何能访问 8520 的设备都能加下载任务（可指定任意目录）、
改默认目录、看队列和日志、关掉服务。设计前提是「家用局域网里的可信设备」。
**不要把这个端口映射到公网。** 细节与其它约束见 [docs/design-notes.md](docs/design-notes.md)。

## 文档索引

| 文档 | 内容 |
|---|---|
| [CHANGELOG.md](CHANGELOG.md) | 从 0.1.x 到 0.30.3 的演进，以及每版踩过的坑 |
| [docs/verification.md](docs/verification.md) | 实机验收手册：每一步该看到什么、失败怎么读 |
| [docs/design-notes.md](docs/design-notes.md) | 接手必读：线程模型、锁、落盘、为什么这么写 |
| [docs/quark-api.md](docs/quark-api.md) | 夸克接口哪些是实测的、哪些是推断的 |
| [docs/archive/plan-stage3.md](docs/archive/plan-stage3.md) | 历史归档：0.3.0 之前的方案稿，已过时 |

## 致谢

部分思路与功能参考了以下开源项目，感谢各位作者的分享：

- **owendswang** — [ps5-web-file-manager](https://github.com/owendswang/ps5-web-file-manager)（服务框架、网页资源加载、启动序列与图标注册）、[wfm-7zip-helper](https://github.com/owendswang/wfm-7zip-helper)（压缩包解压 helper 协议）
- **phantomptr** — [ps5upload](https://github.com/phantomptr/ps5upload)（pkg 安装链路与提权方式）
- **helloxzp** — [ps5-baidupan](https://github.com/helloxzp/ps5-baidupan)（待机保活接口与 USB 待机守卫）
- **strongt1me** — [ps5-cooling-system-center-pro](https://github.com/strongt1me/ps5-cooling-system-center-pro)

## 许可

GPL-3.0-or-later。`src/main.c`、`src/websrv.c`、`src/asset.c` 的骨架来自
[owendswang/ps5-web-file-manager](https://github.com/owendswang/ps5-web-file-manager)，
第三方组件与出处见 [NOTICE.md](NOTICE.md)。
