#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// Byte-level image format sniffing for payloads whose filename or advertised
// Content-Type cannot be trusted (e.g. an OPDS cover at an extensionless URL).
// Pure header, no HAL dependencies, host-testable.
enum class ImageFormat : uint8_t {
  Unknown,
  Jpeg,
  Png,
  Gif,
  WebP,
};

// The detector never reads more than this many leading bytes.
inline constexpr size_t kImageFormatSniffBytes = 12;

inline ImageFormat sniffImageFormat(const uint8_t* bytes, const size_t length) {
  if (bytes == nullptr) return ImageFormat::Unknown;

  if (length >= 3 && bytes[0] == 0xFF && bytes[1] == 0xD8 && bytes[2] == 0xFF) {
    return ImageFormat::Jpeg;
  }

  static constexpr uint8_t kPngSignature[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  if (length >= sizeof(kPngSignature) && std::memcmp(bytes, kPngSignature, sizeof(kPngSignature)) == 0) {
    return ImageFormat::Png;
  }

  if (length >= 6 && (std::memcmp(bytes, "GIF87a", 6) == 0 || std::memcmp(bytes, "GIF89a", 6) == 0)) {
    return ImageFormat::Gif;
  }

  if (length >= 12 && std::memcmp(bytes, "RIFF", 4) == 0 && std::memcmp(bytes + 8, "WEBP", 4) == 0) {
    return ImageFormat::WebP;
  }

  return ImageFormat::Unknown;
}

inline constexpr bool imageFormatIsDecodable(const ImageFormat format) {
  return format == ImageFormat::Jpeg || format == ImageFormat::Png || format == ImageFormat::Gif;
}

inline constexpr const char* imageFormatName(const ImageFormat format) {
  switch (format) {
    case ImageFormat::Jpeg:
      return "JPEG";
    case ImageFormat::Png:
      return "PNG";
    case ImageFormat::Gif:
      return "GIF";
    case ImageFormat::WebP:
      return "WebP";
    case ImageFormat::Unknown:
      break;
  }
  return "unknown";
}

inline constexpr const char* imageFormatExtension(const ImageFormat format) {
  switch (format) {
    case ImageFormat::Jpeg:
      return ".jpg";
    case ImageFormat::Png:
      return ".png";
    case ImageFormat::Gif:
      return ".gif";
    case ImageFormat::WebP:
      return ".webp";
    case ImageFormat::Unknown:
      break;
  }
  return "";
}
