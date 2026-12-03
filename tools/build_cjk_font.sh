#!/usr/bin/env bash
set -euo pipefail

if (( $# < 1 || $# > 2 )); then
    echo "Usage: $0 /path/to/NotoSansCJKsc-Regular.otf [/path/to/NotoSansCJKsc-Bold.otf]" >&2
    exit 2
fi
firmware_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
bold_font=${2:-}
if [[ -n "$bold_font" ]]; then
    bold_font=$(cd -- "$(dirname -- "$bold_font")" && pwd)/$(basename -- "$bold_font")
fi
cd -- "$(dirname -- "$1")"
font_name=$(basename -- "$1")
npx --yes --package=lv_font_conv@1.5.3 lv_font_conv \
    --font "$font_name" --size 14 --bpp 4 --format lvgl --no-compress --no-kerning \
    --lv-include lvgl.h --lv-font-name mageai_cjk_14 \
    --range '0x20-0x7e,0xa0-0x24f,0x2000-0x206f,0x2190-0x21ff,0x2500-0x25ff,0x3000-0x303f,0x3400-0x4dbf,0x4e00-0x9fff,0xff00-0xffef' \
    --output "$firmware_dir/main/fonts/mageai_cjk_14.c"

common=$(python3 - <<'PY'
chars = set()
for first in range(0xb0, 0xf8):
    for second in range(0xa1, 0xff):
        chars.update(bytes((first, second)).decode("gb2312", errors="ignore"))
print("".join(sorted(chars)), end="")
PY
)
for size in 11 17; do
    npx --yes --package=lv_font_conv@1.5.3 lv_font_conv \
        --font "$font_name" --size "$size" --bpp 2 --format lvgl --no-compress --no-kerning \
        --lv-include lvgl.h --lv-font-name "mageai_cjk_$size" --lv-fallback mageai_cjk_14 \
        --range '0x20-0x7e,0xa0-0x24f,0x2000-0x206f,0x3000-0x303f,0xff00-0xffef' \
        --symbols "$common" --output "$firmware_dir/main/fonts/mageai_cjk_$size.c"
done

if [[ -n "$bold_font" ]]; then
    npx --yes --package=lv_font_conv@1.5.3 lv_font_conv \
        --font "$bold_font" --size 14 --bpp 2 --format lvgl --no-compress --no-kerning \
        --lv-include lvgl.h --lv-font-name mageai_cjk_14_bold --lv-fallback mageai_cjk_14 \
        --range '0x20-0x7e,0xa0-0x24f,0x2000-0x206f,0x3000-0x303f,0xff00-0xffef' \
        --symbols "$common" --output "$firmware_dir/main/fonts/mageai_cjk_14_bold.c"
fi

npx --yes --package=lv_font_conv@1.5.3 lv_font_conv \
    --font "$font_name" --size 14 --bpp 4 --format lvgl --no-compress --no-kerning \
    --lv-include lvgl.h --lv-font-name mageai_kana_14 \
    --range '0x3040-0x30ff,0x31f0-0x31ff' \
    --output "$firmware_dir/main/fonts/mageai_kana_14.c"
