#include <Epub/CjkBreaks.h>
#include <Epub/ParsedText.h>
#include <Epub/blocks/TextBlock.h>
#include <Epub/hyphenation/Hyphenator.h>
#include <GfxRenderer.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace {

struct Line {
  std::vector<std::string> words;
  std::vector<int16_t> xpos;
};

// Fixture metrics (stub renderer): every glyph is 8 px wide and a space is 4 px.
std::vector<Line> layout(const std::vector<const char*>& words, const bool hyphenation, const uint16_t width,
                         const uint8_t wordSpacingPercent = 100) {
  GfxRenderer renderer;
  BlockStyle style;
  style.alignment = CssTextAlign::Justify;
  style.textIndentDefined = true;
  ParsedText text(hyphenation, false, style, 0);
  for (const char* word : words) text.addWord(word, EpdFontFamily::REGULAR);
  std::vector<Line> lines;
  text.layoutAndExtractLines(
      renderer, 0, width,
      [&](std::unique_ptr<TextBlock> block, auto) {
        auto& line = lines.emplace_back();
        for (uint16_t i = 0; i < block->wordCount(); ++i) {
          line.words.emplace_back(block->wordText(i));
          line.xpos.push_back(block->wordXpos(i));
        }
      },
      true, 0, wordSpacingPercent);
  return lines;
}

std::vector<Line> layoutParsed(ParsedText& text, const uint16_t width) {
  GfxRenderer renderer;
  std::vector<Line> lines;
  text.layoutAndExtractLines(renderer, 0, width, [&](std::unique_ptr<TextBlock> block, auto) {
    auto& line = lines.emplace_back();
    for (uint16_t i = 0; i < block->wordCount(); ++i) {
      line.words.emplace_back(block->wordText(i));
      line.xpos.push_back(block->wordXpos(i));
    }
  });
  return lines;
}

std::vector<std::vector<std::string>> wordsOf(const std::vector<Line>& lines) {
  std::vector<std::vector<std::string>> result;
  result.reserve(lines.size());
  for (const auto& line : lines) result.push_back(line.words);
  return result;
}

}  // namespace

TEST(JustifyStretch, SparseNonLastLinesStayRagged) {
  {
    const auto lines = layout({"aaaa", "aaaa", "tail"}, false, 80);
    ASSERT_EQ(lines.size(), 2u);
    ASSERT_EQ(lines[0].words.size(), 2u);
    // Two 32 px words and one 4 px space: the 12 px spare stays at the right edge.
    EXPECT_EQ(lines[0].xpos, (std::vector<int16_t>{0, 36}));
  }
  {
    const auto lines = layout({"aaaa", "aaaa", "aaaa", "tail"}, false, 120);
    ASSERT_EQ(lines.size(), 2u);
    ASSERT_EQ(lines[0].words.size(), 3u);
    // Three 32 px words and two 4 px spaces: the 16 px spare stays at the right edge.
    EXPECT_EQ(lines[0].xpos, (std::vector<int16_t>{0, 36, 72}));
  }
}

TEST(JustifyStretch, CappedGapLeavesEdgeSlack) {
  const auto lines = layout({"aaaa", "aaaa", "aaaa", "aaaa", "zzzzzzzzzz"}, false, 170);
  ASSERT_EQ(lines.size(), 2u);
  ASSERT_EQ(lines[0].words.size(), 4u);
  // 4 x 32 px words and 3 x 4 px spaces leave 30 px: 10 px per gap uncapped,
  // but the 2x limit allows only 8 px, leaving 6 px of slack at the right edge.
  EXPECT_EQ(lines[0].xpos, (std::vector<int16_t>{0, 44, 88, 132}));
  EXPECT_EQ(170 - (lines[0].xpos[3] + 32), 6);
}

TEST(JustifyStretch, CapUsesScaledNaturalSpace) {
  const auto lines = layout({"aaaa", "aaaa", "aaaa", "aaaa", "zzzzzzzzzz"}, false, 190, 150);
  ASSERT_EQ(lines.size(), 2u);
  ASSERT_EQ(lines[0].words.size(), 4u);
  // 150% word spacing scales a natural 4 px space to 6 px, so the cap is 12 px.
  EXPECT_EQ(lines[0].xpos, (std::vector<int16_t>{0, 50, 100, 150}));
  EXPECT_EQ(190 - (lines[0].xpos[3] + 32), 8);
}

TEST(JustifyStretch, DenseLineKeepsUncappedLayout) {
  const auto lines = layout({"aaaa", "aaaa", "aaaa", "aaaa", "aaaa", "tail"}, false, 180);
  ASSERT_EQ(lines.size(), 2u);
  ASSERT_EQ(lines[0].words.size(), 5u);
  // 5 x 32 px words and 4 x 4 px spaces leave 4 px: four gaps still receive 1 px each.
  EXPECT_EQ(lines[0].xpos, (std::vector<int16_t>{0, 37, 74, 111, 148}));
}

TEST(JustifyStretch, CjkGapsUseFontSpaceCapWithoutLiteralSpaces) {
  BlockStyle style;
  style.alignment = CssTextAlign::Justify;
  style.textIndentDefined = true;
  ParsedText text(false, false, style, 0);
  text.addWord("漢字漢字", EpdFontFamily::REGULAR);
  text.addWord("tailtail", EpdFontFamily::REGULAR);
  const auto lines = layoutParsed(text, 60);
  ASSERT_EQ(lines.size(), 3u);
  ASSERT_EQ(lines[0].words.size(), 4u);
  // Four 8 px CJK tokens with zero-width gaps leave 28 px. The font's scaled 4 px
  // space is the cap reference, so each of the three gaps takes 8 px, not zero.
  EXPECT_EQ(lines[0].xpos, (std::vector<int16_t>{0, 16, 32, 48}));
}

TEST(JustifyStretch, AttachedSpacesUseFontSpaceCap) {
  BlockStyle style;
  style.alignment = CssTextAlign::Justify;
  style.textIndentDefined = true;
  ParsedText text(false, false, style, 0);
  for (int i = 0; i < 3; ++i) {
    text.addWord("aaaa", EpdFontFamily::REGULAR, false, i > 0);
    text.addWord(" ", EpdFontFamily::REGULAR, false, true);
  }
  text.addWord("aaaa", EpdFontFamily::REGULAR, false, true);
  text.addWord("tailtail", EpdFontFamily::REGULAR);
  const auto lines = layoutParsed(text, 170);
  ASSERT_EQ(lines.size(), 2u);
  ASSERT_EQ(lines[0].words.size(), 7u);
  // The three attached 4 px space tokens are the only gaps: 8 px of capped stretch
  // on each makes a 12 px gap and places the visible words at 0, 44, 88 and 132 px.
  const std::vector<int16_t> visibleXpos{lines[0].xpos[0], lines[0].xpos[2], lines[0].xpos[4], lines[0].xpos[6]};
  EXPECT_EQ(visibleXpos, (std::vector<int16_t>{0, 44, 88, 132}));
}

TEST(EmDashLineBreaking, HyphenationOffSplitsAcrossLines) {
  // "foo—" is 4 chars * 8 px = 32 px, fits in 40 px.
  // "bar" is 3 chars * 8 px = 24 px. Total "foo—bar" is 56 px, which exceeds 40 px.
  const auto lines = layout({"foo—bar"}, /*hyphenation=*/false, 40);
  const std::vector<std::vector<std::string>> expected{{"foo—"}, {"bar"}};
  EXPECT_EQ(wordsOf(lines), expected);
}

TEST(EmDashLineBreaking, HyphenationOffKeepsTogetherOnSameLineWithoutGap) {
  // 80 px fits "foo—" (32 px) and "bar" (24 px).
  const auto lines = layout({"foo—bar"}, /*hyphenation=*/false, 80);
  const std::vector<std::vector<std::string>> expected{{"foo—", "bar"}};
  ASSERT_EQ(wordsOf(lines), expected);
  // "bar" attaches directly to "foo—" with kerning 0, so xpos is exactly 0 and 32.
  EXPECT_EQ(lines[0].xpos, (std::vector<int16_t>{0, 32}));
}

TEST(EmDashLineBreaking, MultiEmDashStaysTogether) {
  // "foo——" is 5 chars * 8 px = 40 px. Width 45 fits "foo——", but not "bar".
  const auto lines = layout({"foo——bar"}, /*hyphenation=*/false, 45);
  const std::vector<std::vector<std::string>> expected{{"foo——"}, {"bar"}};
  EXPECT_EQ(wordsOf(lines), expected);
}

TEST(EmDashLineBreaking, MultipleEmDashesInWordCanBreakAtEitherDash) {
  // "foo—" (32 px), "bar—" (32 px), "baz" (24 px). Width 40 px.
  const auto lines = layout({"foo—bar—baz"}, /*hyphenation=*/false, 40);
  const std::vector<std::vector<std::string>> expected{{"foo—"}, {"bar—"}, {"baz"}};
  EXPECT_EQ(wordsOf(lines), expected);
}

TEST(EmDashLineBreaking, HyphenationOnSplitsWithoutInsertedHyphen) {
  const auto lines = layout({"foo—bar"}, /*hyphenation=*/true, 40);
  const std::vector<std::vector<std::string>> expected{{"foo—"}, {"bar"}};
  EXPECT_EQ(wordsOf(lines), expected);
}

TEST(EmDashLineBreaking, MixedCjkAndLatinSplitsAtDash) {
  // "漢" (8 px), "字—" (16 px), "bar" (24 px). Width 30 px fits "漢字—" (24 px), but not "bar".
  const auto lines = layout({"漢字—bar"}, /*hyphenation=*/false, 30);
  const std::vector<std::vector<std::string>> expected{{"漢", "字—"}, {"bar"}};
  EXPECT_EQ(wordsOf(lines), expected);
}

TEST(EmDashLineBreaking, MixedLatinAndCjkSplitsAtDash) {
  // "foo—" (32 px), "漢" (8 px), "字" (8 px). Width 35 px fits "foo—", but wraps CJK text.
  const auto lines = layout({"foo—漢字"}, /*hyphenation=*/false, 35);
  const std::vector<std::vector<std::string>> expected{{"foo—"}, {"漢", "字"}};
  EXPECT_EQ(wordsOf(lines), expected);
}

TEST(EmDashLineBreaking, MixedCjkMultiEmDashStaysTogether) {
  // "漢" (8 px), "字——" (24 px), "bar" (24 px). Width 35 px fits "漢字——", but wraps "bar".
  const auto lines = layout({"漢字——bar"}, /*hyphenation=*/false, 35);
  const std::vector<std::vector<std::string>> expected{{"漢", "字——"}, {"bar"}};
  EXPECT_EQ(wordsOf(lines), expected);
}

TEST(EmDashLineBreaking, ClosingEmDashBeforePunctuationDoesNotSplit) {
  // "hola" (32 px) + space (4 px) + "foo—." (40 px) = 76 px.
  // Width 70 px fits "hola" + " " + "foo—" (68 px), but not ".".
  // The period must stay attached to "foo—", wrapping "foo—." as one unit.
  for (const char* token : {"foo—.", "foo—,", "foo—!", "foo—?", "foo—»", "foo—›"}) {
    const auto lines = layout({"hola", token}, /*hyphenation=*/false, 70);
    const std::vector<std::vector<std::string>> expected{{"hola"}, {token}};
    EXPECT_EQ(wordsOf(lines), expected);
  }
  EXPECT_FALSE(CjkBreaks::boundaryAllowsBreak(0x4E2D, 0x203A));  // › (no-break-before)
  EXPECT_FALSE(CjkBreaks::boundaryAllowsBreak(0x2039, 0x4E2D));  // ‹ (no-break-after)
}

TEST(EmDashLineBreaking, ClosingEmDashBeforePeriodAcrossInlineTagDoesNotSplit) {
  GfxRenderer renderer;
  BlockStyle style;
  style.alignment = CssTextAlign::Justify;
  style.textIndentDefined = true;
  ParsedText text(false, false, style, 0);
  text.addWord("hola", EpdFontFamily::REGULAR);
  text.addWord("foo—", EpdFontFamily::ITALIC);
  text.addWord(".", EpdFontFamily::REGULAR, /*underline=*/false, /*attachToPrevious=*/true);

  std::vector<std::vector<std::string>> actual;
  text.layoutAndExtractLines(renderer, 0, 70, [&](std::unique_ptr<TextBlock> block, auto) {
    auto& line = actual.emplace_back();
    for (uint16_t i = 0; i < block->wordCount(); ++i) {
      line.emplace_back(block->wordText(i));
    }
  });
  const std::vector<std::vector<std::string>> expected{{"hola"}, {"foo—", "."}};
  EXPECT_EQ(actual, expected);
}

TEST(EmDashLineBreaking, SpanishParentheticalEmDashBreaksBeforeWordNotBeforePeriod) {
  // "hola—" (40 px), "dijo—." (48 px). Width 50 px splits after "hola—", keeping "dijo—." together.
  const auto lines = layout({"hola—dijo—."}, /*hyphenation=*/false, 50);
  const std::vector<std::vector<std::string>> expected{{"hola—"}, {"dijo—."}};
  EXPECT_EQ(wordsOf(lines), expected);
}

TEST(HyphenatedLayout, DecomposedAccentsBreakLikeComposed) {
  Hyphenator::setPreferredLanguage("fr");
  const auto composed = layout({"d\u00E9veloppement"}, /*hyphenation=*/true, 72);
  const auto decomposed = layout({"de\u0301veloppement"}, /*hyphenation=*/true, 72);
  ASSERT_GT(composed.size(), 1u);
  EXPECT_EQ(wordsOf(decomposed), wordsOf(composed));
}

TEST(PartialLineLayout, WiderRemainderDoesNotKeepSpeculativeHyphens) {
  Hyphenator::setPreferredLanguage("en");
  for (const bool hyphenation : {false, true}) {
    for (const bool includeLastLine : {false, true}) {
      for (const size_t limit : {0u, 1u, 3u}) {
        SCOPED_TRACE(::testing::Message() << hyphenation << ", " << includeLastLine << ", " << limit);
        GfxRenderer renderer;
        ParsedText text(hyphenation, false, BlockStyle{}, 0);
        for (const char* word : {"nd",  "as",    "Jesus", "times",  "it",  "had", "laid",  "hold",  "him", "and",  "he",
                                 "was", "bound", "with",  "chains", "but", "he",  "would", "break", "the", "bonds"}) {
          text.addWord(word, EpdFontFamily::REGULAR);
        }
        const char* lastWord = hyphenation ? "asunder." : "abcdefghijklmnopqrstuvwxyz";
        text.addWord(lastWord, EpdFontFamily::REGULAR);
        size_t narrowLines = 0;
        text.layoutAndExtractLines(
            renderer, 0, 203,
            [&](std::unique_ptr<TextBlock>, auto) {
              ++narrowLines;
              EXPECT_EQ(text.linesAfterCurrentLine(), -1);
            },
            includeLastLine, 0, 100, limit);
        EXPECT_EQ(narrowLines, limit);

        std::vector<std::string> remainingWords;
        text.layoutAndExtractLines(renderer, 0, 240, [&](std::unique_ptr<TextBlock> block, auto) {
          for (uint16_t i = 0; i < block->wordCount(); ++i) {
            if (block->wordHasDiscretionaryHyphen(i)) {
              EXPECT_EQ(i + 1, block->wordCount());
            }
            remainingWords.emplace_back(block->wordText(i));
          }
        });
        EXPECT_NE(std::find(remainingWords.begin(), remainingWords.end(), lastWord), remainingWords.end());
        EXPECT_TRUE(text.isEmpty());
      }
    }
  }
}

TEST(PartialLineLayout, HoldsTheParagraphLastLineUntilItIsComplete) {
  GfxRenderer renderer;
  ParsedText text(true, false, BlockStyle{}, 0);
  for (const char* word : {"one", "two", "three"}) text.addWord(word, EpdFontFamily::REGULAR);
  size_t lines = 0;
  const auto collect = [&](std::unique_ptr<TextBlock>, auto) { ++lines; };
  text.layoutAndExtractLines(renderer, 0, 60, collect, false, 0, 100, 1);
  EXPECT_EQ(lines, 1u);
  text.layoutAndExtractLines(renderer, 0, 200, collect, false, 0, 100, 3);
  EXPECT_EQ(lines, 1u);
  text.layoutAndExtractLines(renderer, 0, 200, collect);
  EXPECT_EQ(lines, 2u);
  EXPECT_TRUE(text.isEmpty());
}

TEST(PartialLineLayout, SparseLastEmittedLineStaysRaggedWhenMoreTextRemains) {
  for (const bool hyphenation : {false, true}) {
    GfxRenderer renderer;
    ParsedText text(hyphenation, false, BlockStyle{}, 0);
    for (const char* word : {"one", "two", "three"}) text.addWord(word, EpdFontFamily::REGULAR);
    text.layoutAndExtractLines(
        renderer, 0, 80,
        [&](std::unique_ptr<TextBlock> line, auto) {
          ASSERT_EQ(line->wordCount(), 2);
          // One gap is below the floor: the partial line keeps natural spacing
          // even though the paragraph is justified and more text remains.
          EXPECT_EQ(line->wordXpos(1), 28);
        },
        true, 0, 100, 1);
  }
}

TEST(PartialLineLayout, DenseBoundedLineStillJustifiesWhenMoreTextRemains) {
  for (const bool hyphenation : {false, true}) {
    GfxRenderer renderer;
    ParsedText text(hyphenation, false, BlockStyle{}, 0);
    for (const char* word : {"aaaa", "aaaa", "aaaa", "aaaa", "tail"}) text.addWord(word, EpdFontFamily::REGULAR);
    text.layoutAndExtractLines(
        renderer, 0, 170,
        [&](std::unique_ptr<TextBlock> line, auto) {
          ASSERT_EQ(line->wordCount(), 4);
          // Three gaps clear the floor, and the line is not the paragraph's last:
          // a 2x-capped stretch of 8 px per gap must still be applied.
          EXPECT_EQ(line->wordXpos(0), 0);
          EXPECT_EQ(line->wordXpos(1), 44);
          EXPECT_EQ(line->wordXpos(2), 88);
          EXPECT_EQ(line->wordXpos(3), 132);
        },
        true, 0, 100, 1);
  }
}

TEST(PartialLineLayout, BoundedLinesReserveRubyOverhangAtBothMargins) {
  for (const bool hyphenation : {false, true}) {
    for (const bool rubyFirst : {false, true}) {
      GfxRenderer renderer;
      ParsedText text(hyphenation, false, BlockStyle{}, 0);
      text.addWord(rubyFirst ? "a" : "word", EpdFontFamily::REGULAR);
      text.addWord(rubyFirst ? "word" : "a", EpdFontFamily::REGULAR);
      text.addWord("tail", EpdFontFamily::REGULAR);
      text.setRubyForWordAt(rubyFirst ? 0 : 1, "ruby");
      text.layoutAndExtractLines(
          renderer, 0, 52, [&](std::unique_ptr<TextBlock> line, auto) { EXPECT_EQ(line->wordCount(), 1); }, true, 0,
          100, 1);
    }
  }
}

TEST(PartialLineLayout, FollowingTextCanAbsorbRubyOverhang) {
  for (const bool hyphenation : {false, true}) {
    for (const bool attached : {false, true}) {
      for (const size_t limit : {size_t{1}, SIZE_MAX}) {
        GfxRenderer renderer;
        ParsedText text(hyphenation, false, BlockStyle{}, 0);
        text.addWord("a", EpdFontFamily::REGULAR);
        text.setRubyForWordAt(0, attached ? "ruby" : "longer");
        text.addWord("b", EpdFontFamily::REGULAR, false, attached);
        text.layoutAndExtractLines(
            renderer, 0, attached ? 38 : 58,
            [&](std::unique_ptr<TextBlock> line, auto) { EXPECT_EQ(line->wordCount(), 2); }, true, 0, 100, limit);
        EXPECT_TRUE(text.isEmpty());
      }
    }
  }
}
