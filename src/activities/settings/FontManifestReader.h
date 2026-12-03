#pragma once

#include <ArduinoJson.h>
#include <BufferedFile.h>

#include <cstddef>
#include <cstdint>
#include <memory>

// Reads the root families array one object at a time. The activity reads it
// twice so the retained catalog can be sized before it is allocated.
// Two sources are supported: upstream's buffered HalFile for on-disk manifests,
// and the fork's pool-backed response buffer (no SD temp file).
class FontManifestReader {
 public:
  explicit FontManifestReader(HalFile& file)
      : file_(&file),
        buffered_(makeUniqueNoThrow<serialization::BufferedFileReader>(file, 512)),
        directPos_(file.position()) {}
  FontManifestReader(const uint8_t* data, size_t byteLength) : data_(data), size_(byteLength) {}

  int read();
  size_t readBytes(char* dst, size_t len) { return readBytesImpl(dst, len); }
  DeserializationError locateFamilies();
  bool rewindFamilies() { return seek(familiesOffset); }
  DeserializationError nextFamily(JsonDocument& family, const JsonDocument& filter);

 private:
  size_t readBytesImpl(char* dst, size_t len);
  bool seek(size_t target);
  size_t position() const;
  int nextToken();

  HalFile* file_ = nullptr;
  std::unique_ptr<serialization::BufferedFileReader> buffered_;
  size_t directPos_ = 0;
  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
  size_t cursor_ = 0;
  size_t familiesOffset = 0;
};
