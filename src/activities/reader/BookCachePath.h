#pragma once

// Shared mapping from a book's card path to its reading-stats cache dir under
// /.crosspoint (see BookReadingStats::load). Empty for paths that have no
// cache dir (non-book files or unknown extensions).
#include <Epub/CachePath.h>
#include <FsHelpers.h>

#include <string>
#include <string_view>

inline std::string cachePathForBookPath(const std::string& path) {
  if (FsHelpers::hasEpubExtension(std::string_view{path})) {
    return makeEpubCachePath(path, "/.crosspoint", path);
  }
  if (FsHelpers::hasXtcExtension(std::string_view{path})) {
    return std::string("/.crosspoint/xtc_") + std::to_string(std::hash<std::string>{}(path));
  }
  return {};
}
