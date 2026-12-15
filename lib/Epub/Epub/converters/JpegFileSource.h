#pragma once

#include <HalStorage.h>
#include <JPEGDEC.h>

#include <cstdint>

#include "ImageDecodeSource.h"

// Per-open state behind JPEGDEC's untyped fHandle: the caller's HalFile and the
// DataSource wrapping it. jpegOpen() allocates it; jpegClose() frees it. The
// state is per open so a concurrent dimension probe cannot overwrite the
// source a decode is reading (the dimension fallbacks do not hold the decode
// bus).
struct JpegFileSource {
  HalFile file;
  imagebake::DataSource source;
};

// The one place fHandle's void* becomes a JpegFileSource*.
JpegFileSource* jpegFileHandle(void* handle);

// Typed open: opens the file and positions the source at 0.
JpegFileSource* jpegOpenFileSource(const char* filename, int32_t* size);

// JPEGDEC file callbacks (JPEGDEC::open() table).
void* jpegOpen(const char* filename, int32_t* size);
void jpegClose(void* handle);
int32_t jpegRead(JPEGFILE* pFile, uint8_t* pBuf, int32_t len);
int32_t jpegSeek(JPEGFILE* pFile, int32_t pos);
