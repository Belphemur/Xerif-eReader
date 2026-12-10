#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

// Host test shim for HalStorage/HalFile: an in-memory filesystem keyed by
// path, so the binary stats stores can be exercised without an SD card.
// Supports exactly the operations the stores use: openFileForRead/Write
// (O_TRUNC semantics), exists, remove, rename, fileSize, read, write,
// flush/sync/close (no-ops), position.

class HalFile {
 public:
  struct Blob {
    std::vector<uint8_t> bytes;
    size_t pos = 0;
    uint32_t mtime = 0;
  };

  HalFile() = default;
  explicit HalFile(Blob* blob) : blob_(blob) {}

  int read(void* buf, size_t count) {
    if (!blob_) return -1;
    const size_t available = blob_->bytes.size() > blob_->pos ? blob_->bytes.size() - blob_->pos : 0;
    const size_t n = count < available ? count : available;
    memcpy(buf, blob_->bytes.data() + blob_->pos, n);
    blob_->pos += n;
    return static_cast<int>(n);
  }

  size_t write(const void* buf, size_t count) {
    if (!blob_) return 0;
    // Test control: a short write delivers one byte less, like a torn SD write.
    const size_t delivered = (shortWrite && count > 0) ? count - 1 : count;
    if (delivered == 0) return 0;
    if (blob_->pos + delivered > blob_->bytes.size()) {
      blob_->bytes.resize(blob_->pos + delivered);
    }
    memcpy(blob_->bytes.data() + blob_->pos, buf, delivered);
    blob_->pos += delivered;
    return delivered;
  }

  size_t fileSize() const { return blob_ ? blob_->bytes.size() : 0; }
  uint64_t fileSize64() const { return fileSize(); }
  uint32_t modificationTime() const { return blob_ ? blob_->mtime : 0; }
  size_t position() const { return blob_ ? blob_->pos : 0; }
  bool seekSet(size_t offset) {
    if (!blob_) return false;
    if (offset > blob_->bytes.size()) return false;
    blob_->pos = offset;
    return true;
  }
  bool seek(size_t pos) { return seekSet(pos); }
  bool flush() { return true; }
  bool sync() {
    // Test control: injected sync failure (a torn SD write).
    if (failSync) return false;
    return true;
  }
  bool close() { return true; }
  bool isOpen() const { return blob_ != nullptr; }
  operator bool() const { return isOpen(); }

 private:
  Blob* blob_ = nullptr;

 public:
  // Test control: next write() delivers one byte less than requested.
  bool shortWrite = false;
  // Test control: injected sync() failure.
  bool failSync = false;
};

class HalStorage {
 public:
  bool openFileForRead(const char* /*moduleName*/, const std::string& path, HalFile& file) {
    auto it = files_.find(path);
    if (it == files_.end()) return false;
    it->second.pos = 0;  // fresh handle starts at position 0
    file = HalFile(&it->second);
    return true;
  }

  bool openFileForWrite(const char* /*moduleName*/, const std::string& path, HalFile& file) {
    // O_TRUNC semantics, matching SDCardManager::openFileForWrite.
    HalFile::Blob& blob = files_[path];
    blob.bytes.clear();
    blob.pos = 0;
    file = HalFile(&blob);
    if (failShortWriteCount > 0) {
      --failShortWriteCount;
      file.shortWrite = true;
    }
    if (failSyncCount > 0) {
      --failSyncCount;
      file.failSync = true;
    }
    return true;
  }

  // Read-only handle used by the shared EPUB cache-key helper.
  HalFile open(const char* path) {
    HalFile file;
    return openFileForRead("CACHE", path, file) ? file : HalFile{};
  }

  bool exists(const std::string& path) { return files_.count(path) != 0; }

  bool remove(const std::string& path) {
    const size_t n = files_.erase(path);
    lastRemoveMissing_ = (n == 0);
    return true;
  }

  bool rename(const std::string& from, const std::string& to) {
    if (from == failRenameFrom_ && to == failRenameTo_) {
      failRenameFrom_.clear();
      failRenameTo_.clear();
      return false;
    }
    auto it = files_.find(from);
    if (it == files_.end()) return false;
    if (files_.count(to) != 0) return false;  // FatFile::rename fails on existing destination
    files_[to] = it->second;
    files_.erase(it);
    return true;
  }

  // Publish a fully staged temp file over its final path (FAT semantics):
  // refuses when the temp is missing (never touch the destination without a
  // replacement), removes the destination, then renames.
  bool replaceFile(const std::string& tmpPath, const std::string& path) {
    if (!exists(tmpPath)) return false;
    return (!exists(path) || remove(path)) && rename(tmpPath, path);
  }

  // Test hooks.
  bool lastRemoveTargetWasMissing() const { return lastRemoveMissing_; }
  // Next openFileForWrite delivers a short write (count-1), n times.
  void failNextWriteShort(int n = 1) { failShortWriteCount = n; }
  // Next openFileForWrite's handle fails sync(), n times.
  void failNextSync(int n = 1) { failSyncCount = n; }
  void failNextRename(std::string from, std::string to) {
    failRenameFrom_ = std::move(from);
    failRenameTo_ = std::move(to);
  }
  void clear() { files_.clear(); }
  void setModificationTime(const std::string& path, uint32_t mtime) { files_[path].mtime = mtime; }

  static HalStorage& getInstance() {
    static HalStorage instance;
    return instance;
  }

 private:
  std::map<std::string, HalFile::Blob> files_;
  bool lastRemoveMissing_ = false;
  int failShortWriteCount = 0;
  int failSyncCount = 0;
  std::string failRenameFrom_;
  std::string failRenameTo_;
};

#define Storage HalStorage::getInstance()
