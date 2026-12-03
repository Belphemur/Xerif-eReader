#include "FontManifestReader.h"

#include <Logging.h>
#include <StreamingJsonParser.h>

#include <cstring>

size_t FontManifestReader::readBytesImpl(char* dst, size_t len) {
  if (data_ != nullptr) {
    if (cursor_ >= size_) return 0;
    if (len > size_ - cursor_) len = size_ - cursor_;
    std::memcpy(dst, data_ + cursor_, len);
    cursor_ += len;
    return len;
  }
  if (buffered_) return buffered_->read(dst, len);
  // The 512-byte buffered reader is optional; its own allocation can fail.
  if (file_ == nullptr) return 0;
  const int got = file_->read(dst, len);
  if (got <= 0) return 0;
  directPos_ += static_cast<size_t>(got);
  return static_cast<size_t>(got);
}

bool FontManifestReader::seek(const size_t target) {
  if (data_ != nullptr) {
    if (target > size_) return false;
    cursor_ = target;
    return true;
  }
  if (buffered_) return buffered_->seek(target);
  if (file_ == nullptr || !file_->seek(target)) return false;
  directPos_ = target;
  return true;
}

size_t FontManifestReader::position() const {
  if (data_ != nullptr) return cursor_;
  return buffered_ ? buffered_->position() : directPos_;
}

int FontManifestReader::read() {
  char c;
  return readBytes(&c, 1) == 1 ? static_cast<unsigned char>(c) : -1;
}

int FontManifestReader::nextToken() {
  int c;
  do {
    c = read();
  } while (c == ' ' || c == '\t' || c == '\r' || c == '\n');
  return c;
}

DeserializationError FontManifestReader::locateFamilies() {
  if (!seek(0)) return DeserializationError::InvalidInput;
  struct Cursor {
    unsigned depth = 0;
    bool families = false;
  } cursor;
  JsonCallbacks cb{};
  cb.ctx = &cursor;
  cb.onObjectStart = cb.onArrayStart = [](void* p) { ++static_cast<Cursor*>(p)->depth; };
  cb.onObjectEnd = cb.onArrayEnd = [](void* p) { --static_cast<Cursor*>(p)->depth; };
  cb.onKey = [](void* p, const char* key, size_t length) {
    auto& c = *static_cast<Cursor*>(p);
    c.families = c.depth == 1 && length == 8 && memcmp(key, "families", 8) == 0;
  };
  auto parser = makeUniqueNoThrow<StreamingJsonParser>(cb);
  if (!parser) {
    LOG_ERR("FONT", "OOM: %zu byte JSON cursor", sizeof(StreamingJsonParser));
    return DeserializationError::NoMemory;
  }
  char c;
  while (readBytes(&c, 1) && !parser->hasError()) {
    parser->feed(&c, 1);
    if (cursor.families) {
      if (nextToken() != ':' || nextToken() != '[') return DeserializationError::InvalidInput;
      familiesOffset = position();
      return DeserializationError::Ok;
    }
  }
  return DeserializationError::InvalidInput;
}

DeserializationError FontManifestReader::nextFamily(JsonDocument& family, const JsonDocument& filter) {
  const bool first = position() == familiesOffset;
  int token = nextToken();
  if (token == ']') {
    family.clear();
    return DeserializationError::Ok;
  }
  if (!first) {
    if (token != ',') return DeserializationError::InvalidInput;
    token = nextToken();
  }
  if (token != '{' || !seek(position() - 1)) return DeserializationError::InvalidInput;
  return deserializeJson(family, *this, DeserializationOption::Filter(filter));
}
