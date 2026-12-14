#pragma once

/* Injected by the Makefile as -DBUILD_ID=\"<commit sha>\". A file named
 * Pan-DL.elf that answers /api/health with the commit it was built from is
 * the only way to tell a fresh build from a stale copy on the console. */
#ifndef BUILD_ID
#define BUILD_ID "dev"
#endif

/* 0.13 起叫 Pan-DL：两个网盘都支持了，"quark" 这个名字在下载器上已经说不清
 * 自己在干什么。改名很容易漏，所以三个名字只在这里出现一次：
 *
 *   APP_NAME        默认 UA（"Pan-DL/0.13.0"）和通知标题
 *   APP_AUTHOR      启动通知第二行的署名
 *   PROCESS_NAME    写进内核的线程名，也就是进程列表里看到的那个
 *   LEGACY_PROCESS  上一个名字
 *
 * LEGACY_PROCESS 不是装饰。老版本靠 find_pid(PROCESS_NAME) 结束旧实例，改名
 * 之后它只认新名字：用户加载新版时旧进程还挂在 8520 上，新进程只好退到 8521，
 * 而通知报的是 8521 —— 浏览器打开的还是旧版页面，两个进程各自写一份队列。
 * main.c 因此两个名字都清理一遍。 */
#define APP_NAME "Pan-DL"
#define PROCESS_NAME "Pan-DL.elf"
#define LEGACY_PROCESS_NAME "quark-dl.elf"

/* 启动通知里的署名，和仓库/GitHub 账号保持一致。 */
#define APP_AUTHOR "zhengyuechushi"

#ifndef APP_VERSION
#define APP_VERSION "0.1.0"
#endif
