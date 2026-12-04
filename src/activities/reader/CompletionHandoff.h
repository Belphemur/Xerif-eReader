#pragma once

#include <cstdint>
#include <string>
#include <utility>

// Target carried from an End-of-Book pick through the completion achievement
// screen (docs/design/2026-10-20-finish-reading-prompt.md, Amendment 2/ADR-10).
// The reader that raised the pick is replaced by the achievement screen, so the
// surviving activity must own the target and execute it after Continue.
struct CompletionHandoff {
  enum class Target : uint8_t { None, Home, OpenBook };

  Target target = Target::None;
  std::string bookPath;

  bool hasTarget() const { return target != Target::None; }

  static CompletionHandoff home() { return CompletionHandoff{Target::Home, {}}; }
  static CompletionHandoff openBook(std::string path) { return CompletionHandoff{Target::OpenBook, std::move(path)}; }
};
