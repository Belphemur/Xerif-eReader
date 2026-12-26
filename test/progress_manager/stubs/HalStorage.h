// Host-test stub of HalStorage.h — in-memory file map with write/rename/
// remove plus directory entries, so ProgressFile::writeAtomic and the legacy
// cache-tree migration run for real. Host-only: this stub runs on the test
// host, so the firmware PSRAM policy (Rule 19) does not apply to its
// std::string-backed file map.
#pragma once

#include <algorithm>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "HalFile.h"

using String = std::string;

// Directory entries live in the same map the tests clear between cases; the
// marker is never treated as file bytes by openFileFor{Read,Write}.
inline const std::string kStubDirectoryMarker(1, '\x01');

class HalStorage {
 public:
  static HalStorage& getInstance() { return instance; }

  bool openFileForRead(const char*, const char* path, HalFile& file) {
    // Test control: transient card-read failure (file still exists).
    if (failReadCount > 0) {
      --failReadCount;
      return false;
    }
    const auto it = files.find(path);
    if (it == files.end() || it->second == kStubDirectoryMarker) return false;
    // Keep the string alive even if the map entry is erased or renamed while
    // the handle is open: HalFile owns a copy. Read handles never sync back.
    file.openCopy(std::string(it->second), this, path, /*writable=*/false);
    return true;
  }
  bool openFileForRead(const char* moduleName, const String& path, HalFile& file) {
    return openFileForRead(moduleName, path.c_str(), file);
  }
  bool openFileForWrite(const char* moduleName, const char* path, HalFile& file) {
    (void)moduleName;
    ++openWriteCalls;
    // Test control: transient write failure (final file stays untouched).
    if (failWriteCount > 0) {
      --failWriteCount;
      return false;
    }
    const auto it = files.find(path);
    if (it != files.end() && it->second == kStubDirectoryMarker) return false;
    file.openCopy(std::string(), this, path, /*writable=*/true);  // truncate like SdFat's open-for-write
    return true;
  }
  bool openFileForWrite(const char* moduleName, const String& path, HalFile& file) {
    return openFileForWrite(moduleName, path.c_str(), file);
  }
  HalFile open(const char* path, int = 0) {
    HalFile file;
    const auto it = files.find(path);
    if (it == files.end()) return file;
    if (it->second == kStubDirectoryMarker) {
      file.openDirectory(path, this);
    } else {
      file.openCopy(it->second, this, path, /*writable=*/false);
    }
    return file;
  }
  bool exists(const char* path) const { return path != nullptr && files.count(path) != 0; }
  bool isDirectoryPath(const std::string& path) const {
    const auto it = files.find(path);
    return it != files.end() && it->second == kStubDirectoryMarker;
  }
  void childrenFor(const std::string& path, std::vector<std::string>& out) const {
    std::string prefix = path;
    if (prefix.empty() || prefix.back() != '/') prefix += '/';
    for (const auto& [name, bytes] : files) {
      (void)bytes;
      if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) continue;
      const std::string rest = name.substr(prefix.size());
      if (rest.empty() || rest.find('/') != std::string::npos) continue;
      out.push_back(name);
    }
    std::sort(out.begin(), out.end());
  }
  bool remove(const char* path) { return path != nullptr && files.erase(path) != 0; }
  bool rename(const char* from, const char* to) {
    if (from == nullptr || to == nullptr) return false;
    // Test control: injected directory-rename failure (fails once).
    if (failRenameCount > 0) {
      --failRenameCount;
      return false;
    }
    // Test control: injected publish failure (rename fails once).
    if (failReplaceCount > 0) {
      --failReplaceCount;
      return false;
    }
    const auto it = files.find(from);
    if (it == files.end()) return false;
    // SdFat refuses an existing destination (O_EXCL): callers must remove first.
    if (files.count(to) != 0) return false;
    // Directory rename moves the subtree too (real FAT semantics).
    if (it->second == kStubDirectoryMarker) {
      const std::string fromPrefix = std::string(from) + "/";
      const std::string toPrefix = std::string(to) + "/";
      std::vector<std::pair<std::string, std::string>> moves;
      for (const auto& [path, bytes] : files) {
        (void)bytes;
        if (path.compare(0, fromPrefix.size(), fromPrefix) != 0) continue;
        const std::string target = toPrefix + path.substr(fromPrefix.size());
        if (files.count(target) != 0) return false;
        moves.emplace_back(path, target);
      }
      for (const auto& [oldPath, newPath] : moves) {
        files[newPath] = std::move(files[oldPath]);
      }
      for (const auto& [oldPath, newPath] : moves) {
        (void)newPath;
        files.erase(oldPath);
      }
    }
    files[to] = std::move(it->second);
    files.erase(from);
    return true;
  }
  // Publish a fully written temp file over its final path (FAT semantics:
  // the destination must not exist). Refuses when the temp is missing — the
  // destination must never be touched without a replacement.
  bool replaceFile(const char* tmpPath, const char* path) {
    ++replaceFileCalls;
    if (tmpPath == nullptr || path == nullptr) return false;
    if (failReplacePath == path) return false;
    if (!exists(tmpPath)) return false;
    if (!exists(path) || remove(path)) return rename(tmpPath, path);
    return false;
  }
  bool mkdir(const char* path, bool = true) {
    if (!exists(path)) files[path] = kStubDirectoryMarker;
    return true;
  }
  bool rmdir(const char* path) { return remove(path); }
  bool removeDir(const char* path) {
    if (path == nullptr) return false;
    const auto it = files.find(path);
    if (it == files.end() || it->second != kStubDirectoryMarker) return false;
    // Real removeDir recurses: erase every descendant before the marker.
    const std::string prefix = std::string(path) + "/";
    for (auto child = files.begin(); child != files.end();) {
      if (child->first.compare(0, prefix.size(), prefix) == 0) {
        child = files.erase(child);
      } else {
        ++child;
      }
    }
    return files.erase(path) != 0;
  }
  bool saveToPath(const std::string& path, const std::string& bytes) {
    files[path] = bytes;
    return true;
  }

  // Test control: path -> bytes.
  std::map<std::string, std::string> files;
  // Open-for-write failure counter (transient SD error simulation).
  int failWriteCount = 0;
  // Open-for-read failure counter (card error while the file still exists).
  int failReadCount = 0;
  // Publish (replaceFile) failure counter: makes the final rename fail once
  // per counter tick, after the destination was already removed.
  int failReplaceCount = 0;
  // Directory-rename failure counter (rename-first migration fallback tests).
  int failRenameCount = 0;
  // Replace failure for one destination path (publication-after-last-chunk).
  std::string failReplacePath;
  // Operation counters for migration write-avoidance assertions.
  int openWriteCalls = 0;
  int replaceFileCalls = 0;

 private:
  HalStorage() = default;
  static HalStorage instance;
};

#define Storage HalStorage::getInstance()

inline bool HalFile::close() {
  if (!open_) return false;
  open_ = false;
  if (storage_ != nullptr && writable_ && !isDir_) return storage_->saveToPath(path_, data_);
  return true;
}

inline HalFile HalFile::openNextFile() {
  if (!isDir_ || storage_ == nullptr) return {};
  std::vector<std::string> children;
  storage_->childrenFor(path_, children);
  if (cursor >= children.size()) return {};
  HalFile child;
  const std::string& path = children[cursor++];
  if (storage_->isDirectoryPath(path)) {
    child.openDirectory(path, storage_);
  } else {
    child.openCopy(Storage.files.at(path), storage_, path, /*writable=*/false);
  }
  return child;
}

inline size_t HalFile::getName(char* name, size_t len) const {
  const size_t slash = path_.find_last_of('/');
  const std::string base = slash == std::string::npos ? path_ : path_.substr(slash + 1);
  if (len > 0) {
    std::memcpy(name, base.data(), std::min(base.size(), len - 1));
    name[std::min(base.size(), len - 1)] = '\0';
  }
  return base.size();
}
