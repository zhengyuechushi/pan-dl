/* Minimal config.h for the vendored libarchive subset (PS5 musl / Linux).
 * libarchive's archive_platform.h includes PLATFORM_CONFIG_H instead of the
 * generated config.h. Only RAR4/RAR5 + the "none" filter are compiled; none of
 * zlib, bzip2, lzma, iconv or libb2 are referenced. */
#ifndef PAN_DL_LA_CONFIG_H
#define PAN_DL_LA_CONFIG_H

#define STDC_HEADERS 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_STDINT_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_LIMITS_H 1
#define HAVE_ERRNO_H 1
#define HAVE_TIME_H 1
#define HAVE_WCHAR_H 1
#define HAVE_WCTYPE_H 1
#define HAVE_CTYPE_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDDEF_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_SYS_TIME_H 1
#define HAVE_UNISTD_H 1
#define HAVE_FCNTL_H 1
#define HAVE_DIRENT_H 1
#define HAVE_LOCALE_H 1

#define HAVE_WCSCPY 1
#define HAVE_WCSLEN 1
#define HAVE_WMEMCMP 1

#define HAVE_DECL_SIZE_MAX 1
#define HAVE_DECL_SSIZE_MAX 1
#define HAVE_DECL_UINT32_MAX 1
#define HAVE_DECL_INT32_MAX 1
#define HAVE_DECL_INT32_MIN 1
#define HAVE_DECL_UINT64_MAX 1
#define HAVE_DECL_INT64_MAX 1
#define HAVE_DECL_INT64_MIN 1
#define HAVE_DECL_UINTMAX_MAX 1
#define HAVE_DECL_INTMAX_MAX 1
#define HAVE_DECL_INTMAX_MIN 1

#define SIZEOF_INT 4
#define SIZEOF_SIZE_T 8
#define SIZEOF_OFF_T 8
#define SIZEOF_TIME_T 8

#ifdef _WIN32
/* Only used by the host-side unit test harness; the PS5 ELF build never takes
 * this branch. */
#define SIZEOF_LONG 4
#define SIZEOF_WCHAR_T 2
#define HAVE_LOCALTIME_S 1
#else
/* LP64 (PS5 musl and 64-bit Linux): sizeof(long) == 8, wchar_t == 4. */
#define SIZEOF_LONG 8
#define SIZEOF_WCHAR_T 4
#if defined(__has_include)
#if __has_include(<sys/sysmacros.h>)
#define HAVE_SYS_SYSMACROS_H 1
#endif
#else
#define HAVE_SYS_SYSMACROS_H 1
#endif
#define HAVE_LOCALTIME_R 1
#define HAVE_GMTIME_R 1
/* archive_random.c（libarchive 的 __archive_mkstemp 路径引用）需要这两项：
 * HAVE_FCNTL 才会包含 <fcntl.h> 取 open/O_RDONLY；HAVE_PTHREAD_H 给 RC4
 * 熵池加锁。Windows 主机单测不走该分支。 */
#define HAVE_FCNTL 1
#define HAVE_PTHREAD_H 1
#define HAVE_LSTAT 1
#define HAVE_FSTAT 1
#define HAVE_STAT 1
#define HAVE_SETENV 1
#define HAVE_GETENV 1
#define HAVE_MBTOWC 1
#define HAVE_WCTOMB 1
#define HAVE_MBRTOWC 1
#define HAVE_WCRTOMB 1
#define HAVE_BTOWC 1
#define HAVE_WCTOB 1
#define HAVE_TOWLOWER 1
#define HAVE_TOWUPPER 1
#define HAVE_ISWSPACE 1
#define HAVE_SETLOCALE 1
#define HAVE_MKTIME 1
#define HAVE_TIMEGM 1
#define HAVE_STRUCT_TM_TM_GMTOFF 1
#define HAVE_READLINK 1
#define HAVE_SYMLINK 1
#define HAVE_LINK 1
#define HAVE_REALPATH 1
#define HAVE_GETPID 1
#define HAVE_GETUID 1
#define HAVE_GETGID 1
#define HAVE_PWD_H 1
#define HAVE_GRP_H 1
#define HAVE_GETPWNAM 1
#define HAVE_GETPWUID 1
#define HAVE_GETGRNAM 1
#define HAVE_GETGRGID 1
#define HAVE_UTIMENSAT 1
#define HAVE_FUTIMENS 1
#define HAVE_LUTIMES 1
#define HAVE_FUTIMES 1
#define HAVE_MODE_T 1
#define HAVE_UID_T 1
#define HAVE_GID_T 1
#define HAVE_DEV_T 1
#define HAVE_INO_T 1
#define HAVE_OFF_T 1
#define HAVE_SSIZE_T 1
#define HAVE_PID_T 1
#endif

#endif
