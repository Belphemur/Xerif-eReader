#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <vector>

#include "Epub/converters/ImageFormatSniff.h"

namespace {

std::vector<uint8_t> bytes(std::initializer_list<uint8_t> values) { return std::vector<uint8_t>(values); }

TEST(ImageFormatSniffTest, DetectsJpegMagic) {
  const auto data = bytes({0xFF, 0xD8, 0xFF});
  EXPECT_EQ(sniffImageFormat(data.data(), data.size()), ImageFormat::Jpeg);
}

TEST(ImageFormatSniffTest, DetectsPngSignature) {
  const auto data = bytes({0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A});
  EXPECT_EQ(sniffImageFormat(data.data(), data.size()), ImageFormat::Png);
}

TEST(ImageFormatSniffTest, DetectsBothGifSignatures) {
  const auto gif87 = bytes({'G', 'I', 'F', '8', '7', 'a'});
  const auto gif89 = bytes({'G', 'I', 'F', '8', '9', 'a'});
  EXPECT_EQ(sniffImageFormat(gif87.data(), gif87.size()), ImageFormat::Gif);
  EXPECT_EQ(sniffImageFormat(gif89.data(), gif89.size()), ImageFormat::Gif);
}

TEST(ImageFormatSniffTest, DetectsWebpContainer) {
  const auto data = bytes({'R', 'I', 'F', 'F', 0x24, 0x00, 0x00, 0x00, 'W', 'E', 'B', 'P'});
  EXPECT_EQ(sniffImageFormat(data.data(), data.size()), ImageFormat::WebP);
}

TEST(ImageFormatSniffTest, WebpNeedsBothRiffAndWebpChunks) {
  const auto missingWebp = bytes({'R', 'I', 'F', 'F', 0x24, 0x00, 0x00, 0x00, 'W', 'E', 'B', 'X'});
  const auto wrongRiff = bytes({'R', 'I', 'F', 'X', 0x24, 0x00, 0x00, 0x00, 'W', 'E', 'B', 'P'});
  EXPECT_EQ(sniffImageFormat(missingWebp.data(), missingWebp.size()), ImageFormat::Unknown);
  EXPECT_EQ(sniffImageFormat(wrongRiff.data(), wrongRiff.size()), ImageFormat::Unknown);
}

TEST(ImageFormatSniffTest, UnknownPayloadsAreUnknown) {
  const auto bmp = bytes({'B', 'M', 0x36, 0x00, 0x00, 0x00, 0, 0, 0, 0, 0, 0});
  const auto html = bytes({'<', '!', 'D', 'O', 'C', 'T', 'Y', 'P', 'E', ' ', 'h', 't'});
  const auto lowerGif = bytes({'g', 'i', 'f', '8', '9', 'a'});
  EXPECT_EQ(sniffImageFormat(bmp.data(), bmp.size()), ImageFormat::Unknown);
  EXPECT_EQ(sniffImageFormat(html.data(), html.size()), ImageFormat::Unknown);
  EXPECT_EQ(sniffImageFormat(lowerGif.data(), lowerGif.size()), ImageFormat::Unknown);
}

TEST(ImageFormatSniffTest, EmptyAndNullBuffersAreUnknown) {
  EXPECT_EQ(sniffImageFormat(nullptr, 0), ImageFormat::Unknown);
  EXPECT_EQ(sniffImageFormat(nullptr, 12), ImageFormat::Unknown);
  const std::array<uint8_t, 0> empty{};
  EXPECT_EQ(sniffImageFormat(empty.data(), empty.size()), ImageFormat::Unknown);
}

TEST(ImageFormatSniffTest, ShortBuffersNeverReadPastTheirLength) {
  // Each prefix below is a valid signature truncated by one byte and fits in
  // an exact-sized array, so a detector that read past length would overrun.
  const std::array<uint8_t, 1> one{0xFF};
  const std::array<uint8_t, 2> two{0xFF, 0xD8};
  const std::array<uint8_t, 7> pngShort{0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A};
  const std::array<uint8_t, 5> gifShort{'G', 'I', 'F', '8', '9'};
  const std::array<uint8_t, 11> webpShort{'R', 'I', 'F', 'F', 0x24, 0x00,
                                          0x00, 0x00, 'W',  'E',  'B'};
  EXPECT_EQ(sniffImageFormat(one.data(), one.size()), ImageFormat::Unknown);
  EXPECT_EQ(sniffImageFormat(two.data(), two.size()), ImageFormat::Unknown);
  EXPECT_EQ(sniffImageFormat(pngShort.data(), pngShort.size()), ImageFormat::Unknown);
  EXPECT_EQ(sniffImageFormat(gifShort.data(), gifShort.size()), ImageFormat::Unknown);
  EXPECT_EQ(sniffImageFormat(webpShort.data(), webpShort.size()), ImageFormat::Unknown);
}

TEST(ImageFormatSniffTest, NamesAndExtensionsMatchTheDetectedFormat) {
  EXPECT_STREQ(imageFormatName(ImageFormat::Jpeg), "JPEG");
  EXPECT_STREQ(imageFormatName(ImageFormat::Png), "PNG");
  EXPECT_STREQ(imageFormatName(ImageFormat::Gif), "GIF");
  EXPECT_STREQ(imageFormatName(ImageFormat::WebP), "WebP");
  EXPECT_STREQ(imageFormatName(ImageFormat::Unknown), "unknown");
  EXPECT_STREQ(imageFormatExtension(ImageFormat::Jpeg), ".jpg");
  EXPECT_STREQ(imageFormatExtension(ImageFormat::Png), ".png");
  EXPECT_STREQ(imageFormatExtension(ImageFormat::Gif), ".gif");
  EXPECT_STREQ(imageFormatExtension(ImageFormat::WebP), ".webp");
  EXPECT_STREQ(imageFormatExtension(ImageFormat::Unknown), "");
}

TEST(ImageFormatSniffTest, OnlyDecoderBackedFormatsAreDecodable) {
  EXPECT_TRUE(imageFormatIsDecodable(ImageFormat::Jpeg));
  EXPECT_TRUE(imageFormatIsDecodable(ImageFormat::Png));
  EXPECT_TRUE(imageFormatIsDecodable(ImageFormat::Gif));
  EXPECT_FALSE(imageFormatIsDecodable(ImageFormat::WebP));
  EXPECT_FALSE(imageFormatIsDecodable(ImageFormat::Unknown));
}

}  // namespace
