#!/bin/sh
# Regenerates the notification fonts in src/fonts/ (Inter Regular / SemiBold, SIL OFL 1.1, see src/fonts/OFL-Inter.txt).
# Needs: npm i lv_font_conv (any directory) and the Inter OTFs (here: the copies shipped inside Android Studio's JBR).
# Coverage: Basic Latin, Latin-1 Supplement, Latin Extended-A, and – — ‘ ’ ‚ “ ” „ • … ‹ › € ™ −
# Usage: tools/gen_notif_fonts.sh /path/to/lv_font_conv /path/to/dir/with/Inter-Regular.otf+Inter-SemiBold.otf
CONV=${1:-lv_font_conv}; SRC=${2:-"/Applications/Android Studio.app/Contents/jbr/Contents/Home/lib/fonts"}
OUT=$(dirname "$0")/../src/fonts
R="0x20-0x7E,0xA0-0x17F,0x2013,0x2014,0x2018,0x2019,0x201A,0x201C,0x201D,0x201E,0x2022,0x2026,0x2039,0x203A,0x20AC,0x2122,0x2212"
# used sizes: Regular 22 (times, previews) and 26 (message body); SemiBold 22 (app names), 26 (sender, buttons), 30 (title)
for w in reg:Regular:"22 26" semi:SemiBold:"22 26 30"; do
  k=${w%%:*}; rest=${w#*:}; f=${rest%%:*}; sizes=${rest#*:}
  for s in $sizes; do
    "$CONV" --font "$SRC/Inter-$f.otf" -r "$R" --size $s --bpp 4 --format lvgl --lv-include lvgl.h \
      --lv-font-name inter_${k}_$s --no-compress -o "$OUT/inter_${k}_$s.c"
  done
done
