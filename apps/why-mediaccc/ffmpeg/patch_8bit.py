#!/usr/bin/env python3
# H.264 8-bit only: the DSP code exists for bit depths 8, 9, 10, 12 and 14; the other depths take about
# 600 KB of code. The init switches become constant, so the compiler drops the unused depths, and the
# parameter set parser refuses streams above 8 bit (they would need those functions).
# Usage: patch_8bit.py <ffmpeg source dir>
import sys, os
src = os.path.join(sys.argv[1], "libavcodec")

def patch(name, old, new, count=1):
    p = os.path.join(src, name)
    s = open(p).read()
    if new in s:
        return
    if s.count(old) != count:
        sys.exit("%s: expected %d of %r, found %d" % (name, count, old, s.count(old)))
    open(p, "w").write(s.replace(old, new))

patch("h264qpel.c", "    switch (bit_depth) {\n    default:\n        SET_QPEL(8);",
      "    switch (8) { /* 8-bit only */\n    default:\n        SET_QPEL(8);")
patch("h264dsp.c", "    switch (bit_depth) {\n    case 9:\n        H264_DSP(9);",
      "    switch (8) { /* 8-bit only */\n    case 9:\n        H264_DSP(9);")
patch("h264dsp.c", "    if (bit_depth > 8 && bit_depth <= 16) {\n        ADDPX_DSP(16);",
      "    if (0) { /* 8-bit only */\n        ADDPX_DSP(16);")
patch("h264pred.c", "    switch (bit_depth) {\n        case 9:\n            H264_PRED(9)",
      "    switch (8) { /* 8-bit only */\n        case 9:\n            H264_PRED(9)")
patch("h264_ps.c", "    if (sps->bit_depth_luma > 14) {\n        av_log(avctx, AV_LOG_ERROR,\n               \"Invalid luma bit depth=%d\\n\",",
      "    if (sps->bit_depth_luma > 8) { /* 8-bit only */\n        av_log(avctx, AV_LOG_ERROR,\n               \"Invalid luma bit depth=%d\\n\",")
print("patched for 8-bit only")
