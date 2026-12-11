#!/usr/bin/env python3
# H.264 chroma motion compensation, 8 by 8 blocks: with a whole-pixel motion vector (x = y = 0, the usual case in a
# talk) the C code still multiplies every pixel by 64 and rounds. Copy (or average) 4 pixels at a time instead.
# Usage: patch_chroma.py <ffmpeg source dir>
import os, sys
p = os.path.join(sys.argv[1], "libavcodec", "h264chroma_template.c")
s = open(p).read()
if "op_put32" in s:
    sys.exit(0)
old = """    } else {\\
        for ( i = 0; i < h; i++){\\
            OP(dst[0], A * src[0]);\\
            OP(dst[1], A * src[1]);\\
            OP(dst[2], A * src[2]);\\
            OP(dst[3], A * src[3]);\\
            OP(dst[4], A * src[4]);\\
            OP(dst[5], A * src[5]);\\
            OP(dst[6], A * src[6]);\\
            OP(dst[7], A * src[7]);\\"""
new = """    } else if (sizeof(pixel) == 1) {\\
        for (i = 0; i < h; i++) {\\
            OP ## 32((uint8_t *)dst,     AV_RN32(src));\\
            OP ## 32((uint8_t *)dst + 4, AV_RN32(src + 4));\\
            dst += stride;\\
            src += stride;\\
        }\\
    } else {\\
        for ( i = 0; i < h; i++){\\
            OP(dst[0], A * src[0]);\\
            OP(dst[1], A * src[1]);\\
            OP(dst[2], A * src[2]);\\
            OP(dst[3], A * src[3]);\\
            OP(dst[4], A * src[4]);\\
            OP(dst[5], A * src[5]);\\
            OP(dst[6], A * src[6]);\\
            OP(dst[7], A * src[7]);\\"""
if s.count(old) != 1:
    sys.exit("h264chroma_template.c: mc8 copy branch not found")
s = s.replace(old, new)
s = s.replace("""#define op_avg(a, b) a = (((a)+(((b) + 32)>>6)+1)>>1)
#define op_put(a, b) a = (((b) + 32)>>6)
""", """#define op_avg(a, b) a = (((a)+(((b) + 32)>>6)+1)>>1)
#define op_put(a, b) a = (((b) + 32)>>6)
#define op_put32(d, s) AV_WN32(d, s)
#define op_avg32(d, s) AV_WN32(d, rnd_avg32(AV_RN32(d), s))
""")
s = s.replace('#include "libavutil/avassert.h"\n', '#include "libavutil/avassert.h"\n#include "libavutil/intreadwrite.h"\n#include "rnd_avg.h"\n', 1)
open(p, "w").write(s)
