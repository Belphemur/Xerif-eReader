#!/bin/bash

set -e

cd "$(dirname "$0")"

# Font family names and their styles.
# Reader font: Atkinson Hyperlegible Next (AHN), replacing NotoSans.
# Internal font names are now \"atkinson_hn_*\" to match the actual font,
# while NOTOSANS_* enum values and font IDs are retained as aliases
# for backward compatibility with stored user settings (fontFamily=1 → Atkinson).
READER_FONT_STYLES=("Regular" "Italic" "Bold" "BoldItalic")
NOTOSANS_FONT_SIZES=(12 14 16 18)

# Atkinson Hyperlegible Next reader font (replaces NotoSans).
# AHN has no Hebrew or Arabic glyphs, so the font stack appends
# NotoSansHebrew (for UI text shaping with MiniBidi) and NotoSansArabic
# (same reason), ordered by descending priority — same pattern as the
# old NotoSans build. Vietnamese cut is not needed: AHN covers Latin
# Extended Additional (U+1EA0-U+1EF9).
for size in "${NOTOSANS_FONT_SIZES[@]}"; do
  for style in "${READER_FONT_STYLES[@]}"; do
    font_name="atkinson_hn_${size}_$(echo "$style" | tr '[:upper:]' '[:lower:]')"
    # Map style name to Atkinson Hyperlegible Next OTF file names:
    # Italic → RegularItalic (AHN has multiple weights, so the plain style
    # variant is prefixed with its weight name).
    case "$style" in
      "Italic")     ahn_style="RegularItalic" ;;
      "BoldItalic") ahn_style="BoldItalic"    ;;
      *)            ahn_style="$style"        ;;
    esac
    font_path="../builtinFonts/source/AtkinsonHyperlegibleNext/AtkinsonHyperlegibleNext-${ahn_style}.otf"
    output_path="../builtinFonts/${font_name}.h"
    python fontconvert.py "$font_name" "$size" "$font_path" \
      ../builtinFonts/source/NotoSansHebrew/NotoSansHebrew-Regular.ttf \
      ../builtinFonts/source/NotoSansArabic/NotoSansArabic-Regular.ttf \
      --2bit --compress --pnum --zopfli > "$output_path"
    echo "Generated ${output_path}"
  done
done

UI_FONT_SIZES=(10 12)
# Medium, not Regular, is the UI text weight: 1-bit rasterisation at these sizes
# snaps stems to whole pixels, and Regular lands on 2px where Medium lands on 3.
UI_FONT_STYLES=("Medium" "Bold")

python generate-ui-noto-fonts.py

# Arabic glyphs for UI text (menus, file browser titles). The built-in fonts
# must cover the *output* of MiniBidi's do_shape() — contextual presentation
# forms — not base letters, or shaped UI text silently drops glyphs.
# Curated for firmware-size budget: core Arabic (Presentation Forms-B,
# incl. the Lam-Alef ligature forms) plus the Farsi/Urdu extra letters'
# Presentation Forms-A blocks, the few characters shaping leaves at their
# base codepoint, Arabic punctuation, and both digit sets. No harakat and
# no Sindhi/Pashto/Kurdish forms — book text gets those from SD-card fonts.
ARABIC_INTERVALS=(
  --additional-intervals 0x060C,0x060C  # Arabic comma
  --additional-intervals 0x061B,0x061B  # Arabic semicolon
  --additional-intervals 0x061F,0x061F  # Arabic question mark
  --additional-intervals 0x0621,0x0621  # hamza (non-joining, never shaped)
  --additional-intervals 0x0640,0x0640  # tatweel
  --additional-intervals 0x0654,0x0654  # Persian/Urdu ezafe hamza, Arabic hamza carriers
  --additional-intervals 0x0660,0x0669  # Arabic-Indic digits
  --additional-intervals 0x06BA,0x06BA  # noon ghunna base (initial/medial keep base cp)
  --additional-intervals 0x06D4,0x06D4  # Urdu full stop
  --additional-intervals 0x06D5,0x06D5  # ae (isolated; Kurdish/Uyghur/Ottoman) — has no presentation form
  --additional-intervals 0x06F0,0x06F9  # extended Arabic-Indic digits (Farsi/Urdu)
  --additional-intervals 0xFB56,0xFB59  # peh (Farsi)
  --additional-intervals 0xFB66,0xFB69  # tteh (Urdu)
  --additional-intervals 0xFB7A,0xFB7D  # tcheh (Farsi)
  --additional-intervals 0xFB88,0xFB95  # ddal, jeh, rreh (Urdu), keheh, gaf (Farsi/Urdu)
  --additional-intervals 0xFB9E,0xFB9F  # noon ghunna isolated/final (Urdu)
  --additional-intervals 0xFBA6,0xFBB1  # heh goal, heh doachashmee, yeh barree(+hamza) (Urdu)
  --additional-intervals 0xFBFC,0xFBFF  # farsi yeh (Farsi/Urdu)
  --additional-intervals 0xFE80,0xFEFC  # Presentation Forms-B: core Arabic + Lam-Alef
)

for size in "${UI_FONT_SIZES[@]}"; do
  for style in "${UI_FONT_STYLES[@]}"; do
    font_name="ubuntu_${size}_$(echo "$style" | tr '[:upper:]' '[:lower:]')"
    # Upstream #4681: heavy instances cut from the variable fonts (SemiBold
    # 650 / ExtraBold 800) keep strokes solid at the 1-bit cutoff. Noto
    # fallbacks use the same weight so Hebrew/Arabic match the Latin text.
    # The fork's Medium face has no upstream counterpart: it keeps its static
    # Ubuntu-Medium optical cut and the compact --mono bake.
    if [ "$style" = "Bold" ]; then
      font_path="../builtinFonts/source/Ubuntu/UbuntuSans-ExtraBold.ttf"
      latin_fallback_path="../builtinFonts/source/NotoSans/NotoSans-ExtraBold.ttf"
      hebrew_path="../builtinFonts/source/NotoSansHebrew/NotoSansHebrew-ExtraBold.ttf"
      arabic_path="../builtinFonts/source/NotoSansArabic/NotoSansArabic-ExtraBold.ttf"
      stack_paths=("$font_path" "$latin_fallback_path" "$hebrew_path" "$arabic_path")
      leading_hint_args=()
      trailing_hint_args=(--force-autohint)
    else
      font_path="../builtinFonts/source/Ubuntu/Ubuntu-Medium.ttf"
      hebrew_path="../builtinFonts/source/NotoSansHebrew/NotoSansHebrew-UIMedium.ttf"
      arabic_path="../builtinFonts/source/NotoSansArabic/NotoSansArabic-UIMedium.ttf"
      stack_paths=("$font_path" "$hebrew_path" "$arabic_path")
      # Fork carve-out: per-face auto-hinter (never auto-hint Arabic) plus
      # the --mono compact bitstream, which bypasses the greyscale threshold.
      leading_hint_args=(--mono --autohint-font "$hebrew_path" --autohint-font "$font_path")
      trailing_hint_args=()
    fi
    # Ubuntu lacks the Latin Extended Additional block (U+1EA0-U+1EF9) used for
    # Vietnamese tone marks. Append a Vietnamese-only Ubuntu cut so those glyphs
    # are filled from it while every glyph Ubuntu already has stays unchanged
    # (fontstack is ordered by descending priority).
    viet_path="../builtinFonts/source/Ubuntu/Ubuntu-Vietnamese-${style}.ttf"
    output_path="../builtinFonts/${font_name}.h"
    python fontconvert.py "$font_name" "$size" "${stack_paths[@]}" "$viet_path" \
      "${leading_hint_args[@]}" --additional-intervals 0x05D0,0x05EA "${ARABIC_INTERVALS[@]}" \
      "${trailing_hint_args[@]}" > "$output_path"
    echo "Generated ${output_path}"
  done
done

python verify-ui-noto-fonts.py

# Small font: Atkinson Hyperlegible Next Regular at 8pt. The fork's small UI
# face stays in the reader family; upstream's ubuntu_8_regular face is not
# referenced by all.h, build-font-ids.sh or main.cpp on this branch.
python fontconvert.py atkinson_hn_8_regular 8 \
  ../builtinFonts/source/AtkinsonHyperlegibleNext/AtkinsonHyperlegibleNext-Regular.otf \
  ../builtinFonts/source/NotoSansHebrew/NotoSansHebrew-Regular.ttf \
  ../builtinFonts/source/NotoSansArabic/NotoSansArabic-Regular.ttf \
  --additional-intervals 0x05D0,0x05EA "${ARABIC_INTERVALS[@]}" > ../builtinFonts/atkinson_hn_8_regular.h

# Native 2-bit faces for the Plus at 1.5x. UI glyphs are drawn without prewarming.
for spec in "12 Regular" "15 Regular" "15 Bold" "18 Regular" "18 Bold"; do
  read -r size style <<< "$spec"
  font_name="ubuntu_${size}_$(echo $style | tr '[:upper:]' '[:lower:]')_2bit"
  # Same weights as the 1-bit UI faces above.
  ui_style=$([ "$style" = "Bold" ] && echo ExtraBold || echo SemiBold)
  python fontconvert.py $font_name $size \
    ../builtinFonts/source/Ubuntu/UbuntuSans-${ui_style}.ttf \
    ../builtinFonts/source/NotoSans/NotoSans-${ui_style}.ttf \
    ../builtinFonts/source/NotoSansHebrew/NotoSansHebrew-${ui_style}.ttf \
    ../builtinFonts/source/NotoSansArabic/NotoSansArabic-${ui_style}.ttf \
    ../builtinFonts/source/Ubuntu/Ubuntu-Vietnamese-${style}.ttf \
    --2bit --additional-intervals 0x05D0,0x05EA "${ARABIC_INTERVALS[@]}" --force-autohint > ../builtinFonts/${font_name}.h
  echo "Generated ../builtinFonts/${font_name}.h"
done

echo ""
echo "Running compression verification..."
python verify_compression.py ../builtinFonts/
