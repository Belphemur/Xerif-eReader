// Host-test stub of HalStorage.h — enough surface for BookFontLoader tests.
// The fake exposes a controllable file map so tests can exercise the real
// discovery/read paths (unlike a hard-failing stub).
#pragma once

#include <map>
#include <set>
#include <string>

#include "HalFile.h"

// Minimal String stand-in (HalStorage's openFileForRead overload set uses it).
using String = std::string;

class HalStorage {
 public:
  static HalStorage& getInstance() { return instance; }

  bool openFileForRead(const char* moduleName, const char* path, HalFile& file);
  bool openFileForRead(const char* moduleName, const String& path, HalFile& file) {
    return openFileForRead(moduleName, path.c_str(), file);
  }
  HalFile open(const char* path);

  // Test control: populate with path -> bytes. Empty map = all opens fail.
  // Host-only stub: never linked into firmware, so the default allocator is
  // intentional; PSRAMAllocator is not available/meaningful here.
  std::map<std::string, std::string> files;
  // Test control: path -> mtime used by HalFile::modificationTime() (0 = none).
  std::map<std::string, uint32_t> mtimes;
  // Registered directory paths (open() returns a directory handle for them).
  std::set<std::string> dirs;
  // Test control: paths whose Storage.open() must fail (I/O error injection).
  std::set<std::string> failOpens;

  bool openFileForWrite(const char* moduleName, const char* path, HalFile& file);
  bool openFileForWrite(const char* moduleName, const String& path, HalFile& file) {
    return openFileForWrite(moduleName, path.c_str(), file);
  }
  bool remove(const char* path);
  bool rename(const char* oldPath, const char* newPath);
  bool replaceFile(const char* tmpPath, const char* path);
  bool exists(const char* path) { return files.count(path) != 0 || dirs.count(path) != 0; }
  bool ensureDirectoryExists(const char*) { return true; }

 private:
  HalStorage() = default;
  static HalStorage instance;
};

#define Storage HalStorage::getInstance()