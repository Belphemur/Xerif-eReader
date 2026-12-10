#pragma once

#include <HalStorage.h>
#include <Logging.h>

#include <cstdint>
#include <functional>
#include <string>

// Single source of truth for the EPUB book-cache key: path hash plus source
// size and mtime. Epub::makeCachePath and fork-only stats probes both use it.
inline std::string makeEpubCachePath(const std::string& filepath, const std::string& cacheDir,
                                     const std::string& identitySourcePath) {
  uint64_t fileSize = 0;
  uint32_t modificationTime = 0;
  if (HalFile source = Storage.open(identitySourcePath.c_str())) {
    fileSize = source.fileSize64();
    modificationTime = source.modificationTime();
  } else {
    LOG_ERR("EBP", "Could not open book to identify cache: %s", identitySourcePath.c_str());
  }

  return cacheDir + "/epub_" + std::to_string(std::hash<std::string>{}(filepath)) + "_" + std::to_string(fileSize) +
         "_" + std::to_string(modificationTime);
}
