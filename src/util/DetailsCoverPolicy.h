#pragma once

#include <cstdint>

// Which hero layout the shared details page uses for its cover slot:
// - Placeholder: cover slot shown with the home-screen placeholder (empty path)
// - Image: cover slot reserved for the configured cover path
// - TextOnly: no cover slot (showCover false, or the cover failed to decode)
enum class DetailsCoverMode : uint8_t {
  Placeholder,
  Image,
  TextOnly,
};

constexpr DetailsCoverMode detailsCoverMode(const bool showCover, const bool hasCoverPath, const bool decodeFailed) {
  if (!showCover) return DetailsCoverMode::TextOnly;
  if (!hasCoverPath) return DetailsCoverMode::Placeholder;
  if (decodeFailed) return DetailsCoverMode::TextOnly;
  return DetailsCoverMode::Image;
}
