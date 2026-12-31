#pragma once

#include <stddef.h>

/* wfm-7zip-helper 本地 Unix socket 客户端（0.17.6；0.25.0 起内嵌压缩的 helper
 * 镜像，0.27.0 起只使用内嵌镜像、不再扫描其它路径）。
 *
 * Pan-DL 只通过 /system_tmp/wfm-7zip-helper.sock（Linux 主机测试为
 * /tmp/wfm-7zip-helper.sock）调用 wfm-7zip-helper；镜像由构建时注入
 * （embed/wfm-7zip-helper.elf，见 helper_embed.h），运行时释放到
 * /data/pan-dl/wfm-7zip-helper.elf 并经 ELF loader 启动。协议为 20 字节大端
 * 帧头 "W7HP"：
 *   +0  4  magic
 *   +4  2  message type
 *   +6  2  flags（固定 0）
 *   +8  4  payload size
 *   +12 8  request / job id
 * 解析/发送细节与 CPP/7zip/Bundles/WfmHelper 的 WfmProtocol/WfmMain 实现对齐。
 *
 * 密码只存在于内存中的 EXTRACT 请求与任务结构，不落盘、不写日志；发送后
 * 请求缓冲会被清零。 */

#define WFM_HLP_OK 0
#define WFM_HLP_PWD_REQUIRED 1
#define WFM_HLP_BAD_PWD 2
#define WFM_HLP_CANCELED 3
#define WFM_HLP_ERROR 4
#define WFM_HLP_IO 5

/* 0.25.0 流式分卷解压：helper 能力位（与 WfmProtocol.h 对齐），bit0 = 读不到
 * 的下一分卷时阻塞等待其出现。旧版 helper 对 QUERY_CAPS 回 unknown_message。 */
#define WFM_HLP_CAP_STREAM_VOLUME_WAIT 0x00000001u
/* 0.28.0：客户端断开（Pan-DL 进程消失）时 helper 取消流式等卷解压，且
 * wait_ms=0xFFFFFFFF 视为不超时；0.25.0–0.27.0 的内嵌 helper 只有等卷位。 */
#define WFM_HLP_CAP_STREAM_DETACH_CANCEL 0x00000002u
#define WFM_HLP_CAP_STREAM_REQUIRED \
  (WFM_HLP_CAP_STREAM_VOLUME_WAIT | WFM_HLP_CAP_STREAM_DETACH_CANCEL)

typedef struct {
  void (*progress)(void *ctx, unsigned long long done,
                   unsigned long long total);
  int (*cancel)(void *ctx);
  void *ctx;
} wfm_extract_cb;

/* 探测 helper 是否可用：0 可用（PING/PONG 正常），-1 未运行，-2 连上了但
 * 没有有效 PONG（此时不应重启 helper，避免打断已有解压任务）。 */
int wfm_helper_probe(void);

/* 确保 helper 可用（0.27.0 起只使用构建时内嵌的 wfm-7zip-helper.elf，
 * 不再扫描 /data/wfm、Payload Manager、etaHEN 等其它路径）：
 * - 已在运行的 helper 带全部流式能力位（WFM_HLP_CAP_STREAM_REQUIRED：
 *   等卷 + 0.28.0 断连取消）直接返回 0；
 * - 没有 helper 在跑，或跑的是原版/旧版/0.25–0.27 内嵌版（缺少新能力位）时，释放内嵌镜像
 *   （写到 /data/pan-dl/wfm-7zip-helper.elf）并发送到 127.0.0.1:9021
 *   （ELF loader，无长度头，发送完 shutdown(SHUT_WR)）；新 helper 启动时会
 *   按同名进程规则终止旧 helper 并接管 socket；最多等 5 秒 PING 就绪。
 *   替换启动失败但旧 helper 仍能 PING 时退回复用它。
 * 已连上但无 PONG 时直接失败，绝不替换现有进程。返回 0 就绪，
 * -1 失败，err 填可读原因（调用方据此回退内置解压）。 */
int wfm_helper_ensure(char *err, size_t cap);

/* 最近一次 wfm_helper_ensure 成功启动/替换时释放的内嵌 helper 路径；
 * 复用已在运行的 helper 或失败时为空串。仅用于日志，不参与协议。 */
const char *wfm_helper_elf_found(void);

/* 向 helper 发起一次 EXTRACT：source 为压缩包绝对路径，dest_dir 为解压目录
 * （保留包内相对目录结构）。password 可为 NULL/空串；overwrite 为覆盖批准。
 * 返回 WFM_HLP_*；失败时 code（<=63 字节错误码）/ message 填 helper 原文或
 * 本地协议错误说明。job_id 必须唯一。 */
int wfm_helper_extract(const char *source, const char *dest_dir,
                       unsigned long long job_id, const char *password,
                       int overwrite, const wfm_extract_cb *cb,
                       char *code, size_t code_cap, char *message,
                       size_t msg_cap);

/* 0.25.0 查询 helper 能力位（WFM_HLP_CAP_*）；-1 表示旧版 helper / 未运行 /
 * 协议失败（调用方按“不支持流式”处理）。 */
int wfm_helper_caps(void);

/* 0.25.0 流式分卷解压：同 wfm_helper_extract，但以 EXTRACT_STREAM 请求
 * helper；wait_ms>0 时 helper 读不到下一分卷会阻塞等待（上限 wait_ms/卷；
 * 0xFFFFFFFF 表示不超时，直到收到 CANCEL 或连接断开，0.28.0），
 * vol_sizes/vol_count 为各卷字节数（数字分卷与 WinZip 分卷 ZIP 都需要）。 */
int wfm_helper_extract_stream(const char *source, const char *dest_dir,
                              unsigned long long job_id,
                              const char *password, int overwrite,
                              unsigned int wait_ms,
                              const unsigned long long *vol_sizes,
                              int vol_count, const wfm_extract_cb *cb,
                              char *code, size_t code_cap, char *message,
                              size_t msg_cap);

/* 供主机单元测试核对线协议的纯函数（不依赖 socket）。 */
#define WFM_FRAME_HEADER_SIZE 20u
#define WFM_HELPER_MAX_PAYLOAD (1024u * 1024u)
#define WFM_HELPER_MAX_PATH (256u * 1024u)
#define WFM_HELPER_MAX_PASSWORD (256u * 1024u)

void wfm_frame_encode_header(unsigned char *out, unsigned short type,
                             unsigned int payload_size,
                             unsigned long long request_id);
int wfm_frame_decode_header(const unsigned char *in, unsigned short *type,
                            unsigned int *payload_size,
                            unsigned long long *request_id);
/* 构造 EXTRACT payload（大端）：保留(0)/密码长/条目数/保留(0) + 密码 +
 * source 长/dest 长/source/dest + TLV(id=1,len=1,overwrite)。返回 malloc
 * 缓冲，调用方发送后应先清零再 free；失败返回 NULL。 */
unsigned char *wfm_build_extract_payload(const char *source,
                                         const char *dest_dir,
                                         const char *password, int overwrite,
                                         unsigned int *out_size);
/* 0.25.0 构造 EXTRACT_STREAM payload：在上面基础上追加 TLV id=3（wait_ms，
 * 4 字节大端）与 id=4（vol_count 个 8 字节大端卷大小）。 */
unsigned char *wfm_build_extract_stream_payload(
    const char *source, const char *dest_dir, const char *password,
    int overwrite, unsigned int wait_ms,
    const unsigned long long *vol_sizes, int vol_count,
    unsigned int *out_size);
