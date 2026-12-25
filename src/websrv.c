/* Derived from owendswang/ps5-web-file-manager (GPL-3.0-or-later): the MHD
 * daemon setup, the socket tuning and the accept loop are kept as-is because
 * that payload is verified to serve correctly on real hardware. The upload
 * streaming and file-manager routing are removed; requests go to api.c.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 3, or (at your option) any
 * later version.
 */

#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arpa/inet.h>
#include <microhttpd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "api.h"
#include "asset.h"
#include "boot.h"
#include "websrv.h"

#define REQUEST_BODY_MAX (4 * 1024 * 1024)
#define HTTP_CONNECTION_MEMORY_LIMIT (8 * 1024 * 1024)
#define HTTP_CONNECTION_MEMORY_INCREMENT (2 * 1024 * 1024)
#define SOCKET_BUFFER_SIZE (512 * 1024)
#define HTTP_BODY_TOO_LARGE 413

static volatile sig_atomic_t g_stop_requested;
static int g_listen_fd = -1;

static void
socket_option(int fd, int level, int option, int value, const char *name) {
  if(setsockopt(fd, level, option, &value, sizeof(value))) {
    printf("HTTP: %s failed: %s\n", name, strerror(errno));
  }
}

static void
websrv_tune_connection_socket(int fd) {
  const int sndbuf = SOCKET_BUFFER_SIZE;
  const int nodelay = 1;

  /* OrbisOS HTTP sockets need an explicit send buffer to fill a GbE link. */
  socket_option(fd, SOL_SOCKET, SO_SNDBUF, sndbuf, "SO_SNDBUF");
  socket_option(fd, IPPROTO_TCP, TCP_NODELAY, nodelay, "TCP_NODELAY");
}

typedef struct request_context {
  char *body;
  size_t size;
  int too_large;
} request_context_t;

static enum MHD_Result
websrv_body_too_large(struct MHD_Connection *conn) {
  static const char json[] =
    "{\"ok\":false,\"error\":\"request body is too large\"}";
  struct MHD_Response *resp =
    MHD_create_response_from_buffer(sizeof(json) - 1, (void *)json,
                                    MHD_RESPMEM_PERSISTENT);
  enum MHD_Result ret;

  if(!resp) {
    return MHD_NO;
  }
  MHD_add_response_header(resp, MHD_HTTP_HEADER_CONTENT_TYPE,
                          "application/json");
  ret = websrv_queue_response(conn, HTTP_BODY_TOO_LARGE, resp);
  MHD_destroy_response(resp);
  return ret;
}

enum MHD_Result
websrv_queue_response(struct MHD_Connection *conn, unsigned int status,
                      struct MHD_Response *resp) {
  /* No Access-Control-Allow-Origin here, on purpose.
   *
   * The page is served from this same origin, so it never needed CORS. A "*"
   * only widened the blast radius: any site the user happens to have open in
   * the console browser could read /api/dl/list and /api/diag across origins -
   * and with them the queue, the paths, and the signed CDN links - or drive
   * /api/dl/add and /api/settings. Everything this server exposes is meant for
   * the machine it runs on, not for every page that can reach its port. */
  MHD_add_response_header(resp, MHD_HTTP_HEADER_CACHE_CONTROL, "no-store");
  return MHD_queue_response(conn, status, resp);
}

void
websrv_stop(void) {
  g_stop_requested = 1;
  if(g_listen_fd >= 0) {
    shutdown(g_listen_fd, SHUT_RDWR);
  }
}

int
websrv_stop_requested(void) {
  return g_stop_requested;
}

static enum MHD_Result
websrv_on_request(void *cls, struct MHD_Connection *conn, const char *url,
                  const char *method, const char *version,
                  const char *upload_data, size_t *upload_data_size,
                  void **con_cls) {
  request_context_t *ctx = *con_cls;
  (void)cls;
  (void)version;

  if(strcmp(method, MHD_HTTP_METHOD_GET) &&
     strcmp(method, MHD_HTTP_METHOD_POST) &&
     strcmp(method, MHD_HTTP_METHOD_HEAD)) {
    return MHD_NO;
  }

  if(!ctx) {
    if(!(ctx = calloc(1, sizeof(*ctx)))) {
      return MHD_NO;
    }
    *con_cls = ctx;
    return MHD_YES;
  }

  if(*upload_data_size) {
    size_t chunk_size = *upload_data_size;

    if(chunk_size > REQUEST_BODY_MAX - ctx->size) {
      ctx->too_large = 1;
    } else if(!ctx->too_large) {
      char *body = realloc(ctx->body, ctx->size + chunk_size + 1);
      if(!body) {
        return MHD_NO;
      }
      ctx->body = body;
      memcpy(ctx->body + ctx->size, upload_data, chunk_size);
      ctx->size += chunk_size;
      ctx->body[ctx->size] = 0;
    }
    *upload_data_size = 0;
    return MHD_YES;
  }

  if(ctx->too_large) {
    return websrv_body_too_large(conn);
  }

  if(!strncmp(url, "/api/", 5)) {
    return api_request(conn, url, method, ctx->body, ctx->size);
  }
  if(!strcmp(url, "/") || !url[0]) {
    return asset_request(conn, "/index.html");
  }
  if(!strcmp(url, "/favicon.ico")) {
    return asset_request(conn, "/icon0.png");
  }
  return asset_request(conn, url);
}

static void
websrv_on_completed(void *cls, struct MHD_Connection *connection,
                    void **con_cls, enum MHD_RequestTerminationCode toe) {
  (void)cls;
  (void)connection;
  (void)toe;
  request_context_t *ctx = *con_cls;

  if(ctx) {
    free(ctx->body);
    free(ctx);
  }
  *con_cls = NULL;
}

/* 0.19.0 监听自愈：从本机连一下自己的监听端口，判断 accept 用的 socket 是否
 * 仍然有效。成功返回 0；失败（休眠唤醒/网络切换后旧 socket 失效）返回 -1。 */
static int
websrv_probe_self(unsigned short port) {
  struct sockaddr_in addr;
  struct pollfd pfd;
  int fd;
  int fl;
  int rc;
  int err = 0;
  socklen_t elen = sizeof(err);

  fd = socket(AF_INET, SOCK_STREAM, 0);
  if(fd < 0) {
    return -1;
  }
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(port);
  fl = fcntl(fd, F_GETFL, 0);
  if(fl >= 0) {
    (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  }
  rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
  if(rc != 0) {
    if(errno != EINPROGRESS) {
      close(fd);
      return -1;
    }
    pfd.fd = fd;
    pfd.events = POLLOUT;
    pfd.revents = 0;
    if(poll(&pfd, 1, 400) <= 0) {
      close(fd);
      return -1;
    }
    if(getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
      close(fd);
      return -1;
    }
  }
  close(fd);
  return 0;
}

int
websrv_listen(unsigned short port) {
  struct sockaddr_in server_addr;
  struct sockaddr_in client_addr;
  struct MHD_Daemon *httpd;
  socklen_t addr_len;
  int connfd;
  int srvfd;
  long long mono_prev;
  long long wall_prev;

  signal(SIGPIPE, SIG_IGN);

  if((srvfd = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
    perror("socket");
    return -1;
  }

  if(setsockopt(srvfd, SOL_SOCKET, SO_REUSEADDR, &(int){1}, sizeof(int)) < 0) {
    perror("setsockopt");
    close(srvfd);
    return -1;
  }
  {
    const int rcvbuf = SOCKET_BUFFER_SIZE;

    /* Set before listen so accepted PS5 sockets inherit the larger window. */
    socket_option(srvfd, SOL_SOCKET, SO_RCVBUF, rcvbuf, "SO_RCVBUF");
  }

  memset(&server_addr, 0, sizeof(server_addr));
  server_addr.sin_family = AF_INET;
  server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
  server_addr.sin_port = htons(port);

  if(bind(srvfd, (struct sockaddr *)&server_addr, sizeof(server_addr))) {
    perror("bind");
    close(srvfd);
    return -1;
  }
  if(listen(srvfd, 16)) {
    perror("listen");
    close(srvfd);
    return -1;
  }

  g_stop_requested = 0;
  g_listen_fd = srvfd;
  {
    struct timespec ts0;
    struct timeval tv0;

    mono_prev = 0;
    wall_prev = 0;
    if(clock_gettime(CLOCK_MONOTONIC, &ts0) == 0) {
      mono_prev = (long long)ts0.tv_sec * 1000LL + ts0.tv_nsec / 1000000LL;
    }
    if(gettimeofday(&tv0, NULL) == 0) {
      wall_prev = (long long)tv0.tv_sec * 1000LL + tv0.tv_usec / 1000LL;
    }
  }

  /* One polling thread, not one thread per connection.
   *
   * Two reasons, and the first one is what a console actually showed: every
   * handler here needs a handful of kilobytes of scratch space, and a worker
   * thread that is created per connection has whatever stack the platform
   * hands it, which on this payload is not something to bet a login flow on.
   * With a single thread the scratch buffers live in .bss instead of a stack.
   *
   * The second: `__thread` is not usable here. This toolchain links the ELF
   * with no PT_TLS segment, so thread-locals silently degrade to ordinary
   * globals - shared, with no diagnostic. Serialising the handlers makes them
   * genuinely private. Downloads keep their own threads and are untouched;
   * what gets serialised is page requests, which are short and few. */
  if(!(httpd = MHD_start_daemon(MHD_USE_INTERNAL_POLLING_THREAD | MHD_USE_ITC |
                                MHD_USE_NO_LISTEN_SOCKET | MHD_USE_TURBO,
                                0, NULL, NULL, &websrv_on_request, NULL,
                                MHD_OPTION_CONNECTION_MEMORY_LIMIT,
                                (size_t)HTTP_CONNECTION_MEMORY_LIMIT,
                                MHD_OPTION_CONNECTION_MEMORY_INCREMENT,
                                (size_t)HTTP_CONNECTION_MEMORY_INCREMENT,
                                /* Adding a folder used to be one round trip and
                                 * is now one per file when the service refuses
                                 * the group, so a single request can stay open
                                 * for minutes. The default timeout would cut
                                 * the page off with the queue half filled and
                                 * nothing written down. */
                                MHD_OPTION_CONNECTION_TIMEOUT, (unsigned int)300,
                                MHD_OPTION_NOTIFY_COMPLETED,
                                &websrv_on_completed, NULL, MHD_OPTION_END))) {
    perror("MHD_start_daemon");
    close(srvfd);
    g_listen_fd = -1;
    return -1;
  }

  while(!g_stop_requested) {
    struct pollfd pfd;
    int pr;
    {
      /* 0.19.0 监听自愈：深度睡眠唤醒后，旧监听 socket 的 accept() 会持续
       * 报错（163），新 socket 正常。poll 每 2 秒醒一次，顺手看墙钟有没有比
       * 单调钟多走一截（主机睡过一觉），发现就主动退出让 main 重建监听。 */
      struct timespec ts;
      struct timeval tv;
      long long mono = 0;
      long long wall = 0;

      if(clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        mono = (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
      }
      if(gettimeofday(&tv, NULL) == 0) {
        wall = (long long)tv.tv_sec * 1000LL + tv.tv_usec / 1000LL;
      }
      if(wall - wall_prev > mono - mono_prev + 5000) {
        boot_trace("监听端口 %u：检测到主机休眠过（墙钟 +%llds），重建监听",
                   (unsigned)port, (wall - wall_prev) / 1000);
        break;
      }
      mono_prev = mono;
      wall_prev = wall;
    }
    pfd.fd = srvfd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    pr = poll(&pfd, 1, 2000);
    if(pr < 0) {
      if(errno == EINTR) {
        continue;
      }
      if(!g_stop_requested) {
        perror("poll");
      }
      break;
    }
    if(pr == 0) {
      /* 空闲时自探一下监听：连不上说明 socket 已随休眠失效，立刻重建。 */
      if(!g_stop_requested && websrv_probe_self(port) != 0) {
        boot_trace("监听端口 %u：自探失败（疑似休眠/网络切换后失效），重建监听",
                   (unsigned)port);
        break;
      }
      continue;
    }
    if(!(pfd.revents & POLLIN)) {
      if(!g_stop_requested) {
        boot_trace("监听端口 %u：poll 报告异常 revents=0x%x，重建监听",
                   (unsigned)port, (unsigned)pfd.revents);
      }
      break;
    }
    addr_len = sizeof(client_addr);
    if((connfd = accept(srvfd, (struct sockaddr *)&client_addr, &addr_len)) < 0) {
      if(!g_stop_requested) {
        boot_trace("监听端口 %u：accept 失败 errno=%d，重建监听",
                   (unsigned)port, errno);
        perror("accept");
      }
      break;
    }
    websrv_tune_connection_socket(connfd);
    if(MHD_add_connection(httpd, connfd, (struct sockaddr *)&client_addr,
                          addr_len) != MHD_YES) {
      perror("MHD_add_connection");
      close(connfd);
      break;
    }
  }

  MHD_stop_daemon(httpd);
  g_listen_fd = -1;
  return close(srvfd);
}

unsigned short
websrv_port(void) {
  struct sockaddr_in address;
  socklen_t size = sizeof(address);
  return g_listen_fd >= 0 && !getsockname(g_listen_fd, (struct sockaddr *)&address, &size) ?
    ntohs(address.sin_port) : 0;
}
