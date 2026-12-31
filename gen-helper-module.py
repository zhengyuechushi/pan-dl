#!/usr/bin/env python3
# encoding: utf-8
# 0.25.0 B2：把 wfm-7zip-helper.elf 以 raw deflate 压进 Pan-DL（gen/helper_elf.c）。
# 输入不存在或不是 ELF 时输出空桩（构建仍可继续，运行时退回本机 helper）。

import sys
import zlib


def emit_stub(out):
    out.write('/* 自动生成：未提供内嵌 wfm-7zip-helper.elf（空桩）。 */\n')
    out.write('#include <stddef.h>\n#include "helper_embed.h"\n\n')
    out.write('const unsigned char *\n'
              'pan_dl_helper_image(unsigned long *out_size) {\n'
              '  if(out_size) {\n    *out_size = 0;\n  }\n'
              '  return NULL;\n}\n\n')
    out.write('unsigned long\npan_dl_helper_raw_size(void) {\n  return 0;\n}\n')


def main():
    if len(sys.argv) != 3:
        sys.stderr.write('usage: gen-helper-module.py <helper.elf> <out.c>\n')
        return 1
    src, dst = sys.argv[1], sys.argv[2]
    try:
        with open(src, 'rb') as f:
            raw = f.read()
    except OSError:
        raw = b''
    if len(raw) < 64 or raw[:4] != b'\x7fELF':
        with open(dst, 'w', encoding='utf-8') as f:
            emit_stub(f)
        print('helper_elf: no %s, embedded stub' % src)
        return 0
    co = zlib.compressobj(9, zlib.DEFLATED, -15)
    comp = co.compress(raw) + co.flush()
    with open(dst, 'w', encoding='utf-8') as f:
        f.write('/* 自动生成：内嵌 wfm-7zip-helper.elf（raw deflate，'
                'miniz tinfl 解压）。 */\n')
        f.write('#include <stddef.h>\n#include "helper_embed.h"\n\n')
        f.write('static const unsigned char kHelperDeflate[] = {\n')
        for i in range(0, len(comp), 16):
            f.write('  ' + ', '.join('0x%02x' % b for b in comp[i:i + 16]) +
                    ',\n')
        f.write('};\n\n')
        f.write('const unsigned char *\n'
                'pan_dl_helper_image(unsigned long *out_size) {\n'
                '  if(out_size) {\n'
                '    *out_size = (unsigned long)sizeof(kHelperDeflate);\n'
                '  }\n'
                '  return kHelperDeflate;\n}\n\n')
        f.write('unsigned long\npan_dl_helper_raw_size(void) {\n'
                '  return %dUL;\n}\n' % len(raw))
    print('helper_elf: embedded %s (%d -> %d bytes, %.1f%%)' %
          (src, len(raw), len(comp), 100.0 * len(comp) / len(raw)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
