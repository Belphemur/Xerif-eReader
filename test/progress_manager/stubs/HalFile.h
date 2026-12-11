// Host-test stub of HalFile — owns its bytes while open; only writable
// handles sync back on close, so the HalStorage stub can erase/rename map
// entries without dangling. Directory handles enumerate the fake file map.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

class HalStorage;

class HalFile {
 public:
  // Wired by HalStorage::openFileFor{Read,Write} / open(); only a writable
  // handle syncs back on close — a read handle never persists its copy.
  void openCopy(std::string bytes, HalStorage* storage, std::string path, bool writable = false) {
    open_ = true;
    isDir_ = false;
    cursor = 0;
    data_ = std::move(bytes);
    storage_ = storage;
    path_ = std::move(path);
    writable_ = writable;
  }
  void openDirectory(std::string path, HalStorage* storage) {
    open_ = true;
    isDir_ = true;
    cursor = 0;
    data_.clear();
    storage_ = storage;
    path_ = std::move(path);
    writable_ = false;
  }
  size_t cursor = 0;

  bool isOpen() const { return open_; }
  explicit operator bool() const { return open_; }
  bool isDirectory() const { return open_ && isDir_; }
  uint32_t modificationTime() const { return 0; }
  uint64_t fileSize64() const { return open_ && !isDir_ ? data_.size() : 0; }
  size_t fileSize() const { return static_cast<size_t>(fileSize64()); }
  size_t size() const { return fileSize(); }
  size_t position() const { return cursor; }
  bool seek64(uint64_t pos) {
    if (!open_ || isDir_ || pos > data_.size()) return false;
    cursor = static_cast<size_t>(pos);
    return true;
  }
  bool seek(size_t pos) { return seek64(pos); }
  bool seekSet(size_t pos) { return seek64(pos); }
  void rewindDirectory() { cursor = 0; }
  HalFile openNextFile();
  size_t getName(char* name, size_t len) const;
  int read(void* buf, size_t count) {
    if (!open_ || isDir_ || cursor >= data_.size()) return 0;
    // Subtraction form: no unsigned overflow before the bound decision.
    const size_t avail = data_.size() - cursor;
    const size_t n = count <= avail ? count : avail;
    for (size_t i = 0; i < n; ++i) static_cast<char*>(buf)[i] = data_[cursor + i];
    cursor += n;
    return static_cast<int>(n);
  }
  size_t write(const void* buf, size_t count) {
    if (!open_ || isDir_ || cursor > data_.size()) return 0;
    const auto* b = static_cast<const char*>(buf);
    // Subtraction form for the span check, plus a wrap guard so the resize
    // argument cannot overflow: cursor + count must be representable.
    if (count > SIZE_MAX - cursor) return 0;
    if (count > data_.size() - cursor) data_.resize(cursor + count);
    for (size_t i = 0; i < count; ++i) data_[cursor + i] = b[i];
    cursor += count;
    return count;
  }
  size_t write(const uint8_t* buf, size_t count) { return write(static_cast<const void*>(buf), count); }
  bool flush() { return isOpen(); }
  bool close();
  // Mirrors DESTRUCTOR_CLOSES_FILE=1: the firmware handle closes at scope
  // exit, and the stub syncs its owned bytes back to the map at that point.
  ~HalFile() {
    if (!close()) {
      // Host stub: close is in-memory and cannot fail in practice, but keep
      // the contract explicit instead of silently dropping the return value.
    }
  }

 private:
  std::string data_;
  std::string path_;
  HalStorage* storage_ = nullptr;  // set only by the host stub on open
  bool open_ = false;
  bool isDir_ = false;
  bool writable_ = false;
};
