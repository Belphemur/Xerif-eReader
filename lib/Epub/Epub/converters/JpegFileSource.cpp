#include "JpegFileSource.h"

#include <Logging.h>

#include <new>
#include <string>
#include <type_traits>

// JPEGFILE::fHandle is void*, so the compiler cannot relate the open
// callback's return to the accessor's cast. Pin both ends of the contract:
// jpegOpen() keeps JPEGDEC's callback signature, and the typed open behind it
// keeps returning JpegFileSource* (which jpegOpen() erases to void*).
static_assert(std::is_same_v<JPEG_OPEN_CALLBACK*, decltype(&jpegOpen)>);
static_assert(std::is_same_v<decltype(jpegOpenFileSource("", nullptr)), JpegFileSource*>);

JpegFileSource* jpegFileHandle(void* handle) { return reinterpret_cast<JpegFileSource*>(handle); }

JpegFileSource* jpegOpenFileSource(const char* filename, int32_t* size) {
  auto* src = new (std::nothrow) JpegFileSource();
  if (src == nullptr) {
    LOG_ERR("JPG", "OOM: JPEG source handle");
    return nullptr;
  }
  // JPEGDEC releases this handle through jpegClose().
  if (!Storage.openFileForRead("JPG", std::string(filename), src->file)) {
    delete src;
    return nullptr;
  }
  src->source = imagebake::halFileSource(src->file);
  if (!src->source.openSource(size)) {
    delete src;
    return nullptr;
  }
  return src;
}

void* jpegOpen(const char* filename, int32_t* size) { return jpegOpenFileSource(filename, size); }

void jpegClose(void* handle) {
  JpegFileSource* src = jpegFileHandle(handle);
  if (src != nullptr) {
    src->source.closeSource();
    delete src;
  }
}

// JPEGDEC tracks file position via pFile->iPos internally (e.g. JPEGGetMoreData
// checks iPos < iSize to decide whether more data is available). The callbacks
// MUST maintain iPos to match the actual source position, otherwise progressive
// JPEGs with large headers fail during parsing.
int32_t jpegRead(JPEGFILE* pFile, uint8_t* pBuf, int32_t len) {
  JpegFileSource* handle = jpegFileHandle(pFile->fHandle);
  if (handle == nullptr) return 0;
  const int32_t bytesRead = handle->source.readSource(pBuf, len);
  if (bytesRead < 0) return 0;
  pFile->iPos += bytesRead;
  return bytesRead;
}

int32_t jpegSeek(JPEGFILE* pFile, int32_t pos) {
  JpegFileSource* handle = jpegFileHandle(pFile->fHandle);
  if (handle == nullptr) return -1;
  if (!handle->source.seekSource(pos)) return -1;
  pFile->iPos = pos;
  return pos;
}
