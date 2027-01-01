# Build shape is copied from owendswang/ps5-web-file-manager (GPL-3.0-or-later):
# include prospero.mk, compile a handful of .c files, embed the web assets, strip.
# Keeping the same toolchain invocation is the point — it is known to produce an
# ELF the console loads.
#
# `make linux` builds the same sources against the host so CI can start the server
# and exercise the endpoints, the download engine and the TLS path. Everything
# console-specific is behind __SCE__, which the SDK defines, so the Linux build
# simply skips it.

PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk

# Only the PS5 targets need the cross toolchain; linux/clean must work without it.
ifeq ($(MAKECMDGOALS),)
NEED_PS5 := all
else
NEED_PS5 := $(filter-out linux clean,$(MAKECMDGOALS))
endif
ifneq ($(NEED_PS5),)
ifeq ($(wildcard $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk),)
$(error PS5_PAYLOAD_SDK is undefined or does not contain toolchain/prospero.mk)
endif
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
endif

APP_VERSION := 0.30.2
# 主屏幕条目的 titleId，必须与 assets/param.json 的 titleId 逐字一致。
TITLE_ID    := QDLK85200
BUILD_ID    ?= dev
PYTHON      ?= python3
STRIP       ?= $(PS5_PAYLOAD_SDK)/bin/prospero-strip
PKG_CONFIG  ?= $(PS5_PAYLOAD_SDK)/bin/prospero-pkg-config
HOST_CC     ?= cc
HOST_PKG_CONFIG ?= pkg-config

# Static mbedTLS, built by install-mbedtls.sh. QDL_TLS is defined only when the
# library is actually there, so a build without it still works and the payload
# reports "未编译 TLS" instead of failing to link.
TLS_PREFIX ?= /opt/mbedtls
TLS_CFLAGS := -I$(TLS_PREFIX)/include -DQDL_TLS
TLS_LIBS   := -L$(TLS_PREFIX)/lib -lmbedtls -lmbedx509 -lmbedcrypto

# The version is part of the file name because that is the only place Payload
# Manager can read it from: for anything imported by hand (USB or upload) it
# takes the version out of the file name with the same regex its own cards use
# ("quark-dl_v0.6.0.elf" -> title "quark dl", version "v0.6.0"). A bare
# "quark-dl.elf" is listed with no version at all, which is what made this build
# the only entry on the console's launch list without one.
BIN       := Pan-DL_v$(APP_VERSION).elf
LINUX_BIN := quark-dl-linux
SRCS      := src/main.c src/websrv.c src/api.c src/kern.c src/asset.c src/notify.c \
             src/net.c src/httpc.c src/dl.c src/json.c src/cookie.c src/quark.c \
             src/baidu.c src/bdqrb.c \
             src/boot.c src/shell.c src/launcher.c src/inst.c src/rarstream.c \
             src/wfmhelper.c src/arcsplit.c src/power.c src/storage.c
# libarchive 3.7.9（BSD-2-Clause）裁剪：只启用 RAR4/RAR5 + none filter，
# 不带 zlib/lzma/bz2/iconv，CRC32/BLAKE2/PPMd 均用其内置纯 C 实现。
LA_DIR    := third_party/libarchive
LA_SRCS   := $(addprefix $(LA_DIR)/, archive_read.c archive_read_support_filter_none.c \
             archive_read_support_format_rar.c archive_read_support_format_rar5.c \
             archive_string.c archive_string_sprintf.c archive_rb.c archive_util.c \
             archive_random.c \
             archive_virtual.c archive_check_magic.c archive_entry.c \
             archive_entry_stat.c archive_entry_strmode.c archive_entry_xattr.c \
             archive_entry_sparse.c archive_acl.c archive_cryptor.c \
             archive_blake2s_ref.c archive_blake2sp_ref.c archive_ppmd7.c)
LA_FLAGS  := -I$(LA_DIR) -DPLATFORM_CONFIG_H='"la_config.h"'
SRCS      += $(LA_SRCS)
# miniz（MIT）只取 tinfl 解压器给 ZIP Deflate 流式供数用；关闭无关 API 减体积。
MZ_DIR    := third_party/miniz
MZ_SRCS   := $(MZ_DIR)/miniz_tinfl.c
MZ_FLAGS  := -I$(MZ_DIR) -DMINIZ_NO_STDIO -DMINIZ_NO_TIME \
             -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_ZLIB_APIS
SRCS      += $(MZ_SRCS)
HEADERS   := $(wildcard src/*.h) $(wildcard $(LA_DIR)/*.h) $(LA_DIR)/la_config.h \
             $(wildcard $(MZ_DIR)/*.h)

# icon0.png 和 param.json 由 launcher.c 用 .incbin 直接嵌进 ELF：前者同时是
# 主屏幕图标和页面 favicon，后者是条目描述。两者都不能当普通页面发布，所以
# 从 ASSETS 里排掉；ca.pem 走 gen-ca-module.py，也不走这条路。
# icon1.png 是 icon0.png 的源图（1254x1254），只在做图时用，不发布进 ELF。
ASSETS   := $(filter-out assets/icon0.png assets/icon1.png assets/ca.pem assets/param.json,$(wildcard assets/*))
GEN_SRCS := $(patsubst assets/%,gen/%, $(ASSETS:=.c)) gen/ca_bundle.c gen/helper_elf.c
# 0.25.0 B2：内嵌的 wfm-7zip-helper.elf（带流式等卷能力）。放到 embed/ 下
# 构建时自动压缩嵌入；不存在则生成空桩、运行时退回查找本机已安装的 helper。
HELPER_EMBED ?= embed/wfm-7zip-helper.elf

CFLAGS := -Oz -flto=thin -fno-asynchronous-unwind-tables -fno-unwind-tables \
          -Wall -Werror -ffunction-sections -fdata-sections -Isrc \
          -DAPP_VERSION=\"$(APP_VERSION)\" -DBUILD_ID=\"$(BUILD_ID)\" \
          -DTITLE_ID=\"$(TITLE_ID)\" $(LA_FLAGS) $(MZ_FLAGS)
CFLAGS += `$(PKG_CONFIG) libmicrohttpd --cflags`
CFLAGS += $(TLS_CFLAGS)
LDFLAGS := -Wl,--gc-sections
LDADD   := `$(PKG_CONFIG) libmicrohttpd --libs`
LDADD   += $(TLS_LIBS)
# src/shell.c (sceSystemServiceLaunchWebBrowser) and src/launcher.c
# (sceAppInstUtilInitialize / AppInstallTitleDir) are stubs in these system
# libraries. Console target only: the host build compiles the -1 / no-op
# fallbacks and must not look for PS5 libraries.
LDADD   += -L$(PS5_PAYLOAD_SDK)/target/lib -lSceSystemService -lSceAppInstUtil

LINUX_CFLAGS := -O1 -g -Wall -Werror -Wno-format-truncation -Isrc \
                -DAPP_VERSION=\"$(APP_VERSION)\" -DBUILD_ID=\"$(BUILD_ID)\" \
                -DTITLE_ID=\"$(TITLE_ID)\" $(LA_FLAGS) $(MZ_FLAGS)
LINUX_CFLAGS += `$(HOST_PKG_CONFIG) libmicrohttpd --cflags`
LINUX_CFLAGS += $(TLS_CFLAGS)
LINUX_LDADD  := `$(HOST_PKG_CONFIG) libmicrohttpd --libs` -pthread $(TLS_LIBS)

.PHONY: all deps gen linux linux-deps check-tls clean

all: deps $(BIN)

linux: linux-deps $(LINUX_BIN)

deps:
	@$(PKG_CONFIG) --exists libmicrohttpd || ./install-libmicrohttpd.sh
	@test -f $(TLS_PREFIX)/lib/libmbedtls.a || \
	  (echo "mbedTLS not found in $(TLS_PREFIX); run ./install-mbedtls.sh" >&2; exit 1)

linux-deps:
	@$(HOST_PKG_CONFIG) --exists libmicrohttpd || \
	  (echo "libmicrohttpd development package is required for make linux" >&2; exit 1)
	@test -f $(TLS_PREFIX)/lib/libmbedtls.a || \
	  (echo "mbedTLS not found in $(TLS_PREFIX); run MBEDTLS_PREFIX=$(TLS_PREFIX) MBEDTLS_CC=cc ./install-mbedtls.sh" >&2; exit 1)

gen:
	mkdir -p gen

gen/%.c: assets/% gen-asset-module.py | gen
	$(PYTHON) gen-asset-module.py --path $* $< > $@

# The root store is data, not a page: one string literal per PEM line keeps the
# generated file small enough to compile quickly.
gen/ca_bundle.c: assets/ca.pem gen-ca-module.py | gen
	$(PYTHON) gen-ca-module.py $< -o $@

# 内嵌 helper：输入是可选文件（$(wildcard ...) 为空时生成空桩），依赖脚本本身。
gen/helper_elf.c: gen-helper-module.py $(wildcard $(HELPER_EMBED)) | gen
	$(PYTHON) gen-helper-module.py $(HELPER_EMBED) $@

# param.json / icon0.png are .incbin'd by launcher.c, so they are inputs too.
$(BIN): $(SRCS) $(HEADERS) $(GEN_SRCS) assets/param.json assets/icon0.png Makefile
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(SRCS) $(GEN_SRCS) $(LDADD)
	$(STRIP) $@
	@echo "built $(BIN) $$(wc -c < $(BIN)) bytes, build $(BUILD_ID)"

$(LINUX_BIN): $(SRCS) $(HEADERS) $(GEN_SRCS) Makefile
	$(HOST_CC) $(LINUX_CFLAGS) -o $@ $(SRCS) $(GEN_SRCS) $(LINUX_LDADD)

clean:
	rm -rf $(BIN) $(LINUX_BIN) gen
