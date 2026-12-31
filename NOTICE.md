# 来源与许可

本工程是 PS5 payload（`.elf`），骨架、HTTP 服务层与网页资源加载方式来自：

- **owendswang/ps5-web-file-manager** — GPL-3.0-or-later
  <https://github.com/owendswang/ps5-web-file-manager>

直接沿用并保留原版权头的文件：

| 本工程文件 | 来源 | 改动 |
|---|---|---|
| `src/websrv.c` / `src/websrv.h` | `src/websrv.c`、`src/websrv.h` | 去掉文件管理与上传流式处理，路由改指向 `api.c` |
| `src/asset.c` / `src/asset.h` | `src/asset.c`、`src/asset.h` | 未改动 |
| `src/notify.c` / `src/notify.h` | `src/notify.c`、`src/notify.h` | 未改动 |
| `gen-asset-module.py` | 同名文件 | 未改动 |
| `install-libmicrohttpd.sh` | 同名文件 | 未改动 |
| `src/main.c` 的启动序列 | `src/main.c` | 进程名、端口探测、同名实例清理、监听循环保留原逻辑 |
| `src/launcher.c` / `src/launcher.h` | `src/app_installer.c`（`install_file`、`update_launcher_port`、`/user/app/<TID>/sce_sys` 布局） | 改为按当前监听端口注册网页应用条目；调用方式对齐 SDK 自带 `samples/install_app`，直接链 `-lSceAppInstUtil` 而非按 NID 解析内核符号 |
| `LICENSE` | 项目 LICENSE | GPL-3.0 全文 |

阶段二新增、为本工程新写：`src/net.c`（socket/DNS/TLS 封装）、`src/httpc.c`（HTTP/1.1 客户端）、
`src/dl.c`（下载队列）、`src/ca.h` 与 `gen-ca-module.py`（根证书嵌入）、`install-mbedtls.sh`、
`tools/mockdl.py` 与 `tools/test-stage2.sh`（本地验收）、`assets/index.html` 的下载界面。
另有 `src/kern.c`、`src/build.h`、`src/api.c`、`assets/param.json`、`assets/icon0.png`、
`Makefile`、`ps5/`、`.github/` 自阶段一起即为本工程新写。

## 第三方组件

| 组件 | 许可 | 使用方式 |
|---|---|---|
| mbedTLS 2.28.8（Mbed-TLS/mbedtls） | Apache-2.0 | 由 `install-mbedtls.sh` 以默认配置编译为静态库并链入，未修改源码 |
| Mozilla CA 根证书包（经 <https://curl.se/ca/cacert.pem>） | MPL-2.0 | 原样嵌入为 `assets/ca.pem`，未修改 |
| libarchive 3.7.9（libarchive/libarchive） | BSD-2-Clause | 裁剪内嵌于 `third_party/libarchive/`，仅编译 RAR4/RAR5 读取与纯 C 哈希/解压辅助文件（共 20 个 `.c`）；修改 `archive_read_support_format_rar5.c` 的字典窗口上限（64 MiB → 2048 MiB）与窗口/过滤器缓冲分配方式，其余源码未改动；不使用 UnRAR，避免 UnRAR License 与 GPLv3 冲突 |
| miniz（richgel999/miniz，提交 `347653fb1b4dec254f71cebe3b6ca40fdaeab458`） | MIT | 裁剪内嵌于 `third_party/miniz/`，仅编译 `miniz_tinfl.c` 解压器（关闭 stdio/time/archive/zlib API），用于 ZIP Deflate 流式解压；其余 `.h` 仅为其头文件依赖，`miniz_export.h` 为静态链接空宏包装 |

另外，0.17.6 起 `src/wfmhelper.c` 按 `owendswang/wfm-7zip-helper` 的公开协议文档与
`ps5-web-file-manager` 的客户端实现自行编写了本地 Unix socket 客户端（`W7HP` 帧头、`EXTRACT`
payload、事件处理）；该 helper 是独立程序，0.25.0 起以 raw deflate 压缩形式**内嵌**在 Pan-DL ELF
中（`embed/wfm-7zip-helper.elf`，含本地流式等卷等修改，见 `wfm-7zip-helper` 仓库），0.27.0 起
Pan-DL 只释放并使用这份内嵌镜像，不再查找 `/data/wfm/wfm-7zip-helper.elf` 等路径；原版
`wfm-7zip-helper` 及其修改版须遵守其 LGPL-2.1-or-later / UnRAR License 等许可条款。

libarchive 的 BSD-2-Clause 许可全文见 `third_party/libarchive/COPYING`，miniz 的 MIT 许可全文见
`third_party/miniz/LICENSE`（亦保留在 `miniz_tinfl.c` 文件头版权块中）。

上述组件均可再分发且与 GPLv3 兼容；`assets/ca.pem` 本身即 MPL-2.0 数据的原样副本。

因此本工程整体以 **GPL-3.0-or-later** 分发。分发二进制时须同时提供对应源码。
