#pragma once

/* 0.25.0 B2：构建时由 gen-helper-module.py 内嵌的 wfm-7zip-helper.elf
 * （raw deflate 压缩，运行时用 miniz tinfl 解到 /data/pan-dl/ 再交给 ELF
 * loader）。构建时未提供 embed/wfm-7zip-helper.elf 则生成空桩：
 * pan_dl_helper_image 返回 NULL、pan_dl_helper_raw_size 返回 0，
 * wfm_helper_ensure 退回查找本机已安装的 helper。 */

const unsigned char *pan_dl_helper_image(unsigned long *out_size);
unsigned long pan_dl_helper_raw_size(void);
