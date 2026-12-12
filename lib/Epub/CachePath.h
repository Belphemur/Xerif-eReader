#pragma once

#include <HalStorage.h>
#include <Logging.h>

#include <cstdint>
#include <functional>
#include <string>

// Single source of truth for the EPUB book-cache key: path hash plus source
// size and mtime. Epub::makeCachePath and fork-only stats probes both use it.
inline std::string epubCacheKey(const std::string& filepath) {
  return std::to_string(std::hash<std::string>{}(filepath));
}

inline std::string makeEpubCachePath(const std::string& filepath, const std::string& cacheDir,
                                     const std::string& identitySourcePath, bool* identityRead = nullptr) {
  uint64_t fileSize = 0;
  uint32_t modificationTime = 0;
  HalFile source = Storage.open(identitySourcePath.c_str());
  if (source) {
    fileSize = source.fileSize64();
    modificationTime = source.modificationTime();
  } else {
    LOG_ERR("EBP", "Could not open book to identify cache: %s", identitySourcePath.c_str());
  }
  if (identityRead) *identityRead = static_cast<bool>(source);

  return cacheDir + "/epub_" + epubCacheKey(filepath) + "_" + std::to_string(fileSize) + "_" +
         std::to_string(modificationTime);
}

// Pre-#4766 cache key: the same path hash with no size/mtime suffix. Used only
// by the one-time progress migration, so both schemes share one hash source.
inline std::string makeLegacyEpubCachePath(const std::string& filepath, const std::string& cacheDir) {
  return cacheDir + "/epub_" + epubCacheKey(filepath);
}
