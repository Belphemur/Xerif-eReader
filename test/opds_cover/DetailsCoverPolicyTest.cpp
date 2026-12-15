#include <gtest/gtest.h>

#include "util/DetailsCoverPolicy.h"

namespace {

TEST(DetailsCoverPolicyTest, ShowCoverFalseIsTextOnly) {
  EXPECT_EQ(detailsCoverMode(false, false, false), DetailsCoverMode::TextOnly);
  EXPECT_EQ(detailsCoverMode(false, true, false), DetailsCoverMode::TextOnly);
  EXPECT_EQ(detailsCoverMode(false, true, true), DetailsCoverMode::TextOnly);
}

TEST(DetailsCoverPolicyTest, ConfiguredCoverIsImageUntilDecodeFails) {
  EXPECT_EQ(detailsCoverMode(true, true, false), DetailsCoverMode::Image);
  EXPECT_EQ(detailsCoverMode(true, true, true), DetailsCoverMode::TextOnly);
}

TEST(DetailsCoverPolicyTest, EmptyCoverPathKeepsThePlaceholderSlot) {
  // An empty path has nothing to decode; it keeps the existing placeholder
  // behavior even if a failure latch were somehow set.
  EXPECT_EQ(detailsCoverMode(true, false, false), DetailsCoverMode::Placeholder);
  EXPECT_EQ(detailsCoverMode(true, false, true), DetailsCoverMode::Placeholder);
}

}  // namespace
