#pragma once

// Font-manifest registry record: the TTF family discovery result (after
// refineStyles' metadata sort) persisted across chip resets so a warm boot
// re-verifies the font tree's metadata instead of re-scanning and re-opening
// every face. The key is a metadata fingerprint of both font roots; a policy
// tag pins the backend and refine-rules revision, and the payload FNV
// checksum rejects torn or foreign records.
//
// Layout (little-endian, fixed byte counts):
//   header 24 B: magic u32 | version u16 | reserved u16 | policyTag u32 |
//                fingerprint u32 | checksum u32 | familyCount u8 | reserved 3 B
//   family: name[48] | faceCount u8 | faceCount * face
//   face:   name[48] | file[160] | styleFlags u8 | faceIndex u8 |
//           fileSize u32 | mtime u32

#include <cstddef>
#include <cstdint>

namespace font_manifest {

constexpr char kFilePath[] = "/.crosspoint/fonts/manifest.bin";
constexpr char kTempFilePath[] = "/.crosspoint/fonts/manifest.bin.tmp";
constexpr uint32_t kMagic = 0x464D414Eu;  // "FMAN"
constexpr uint16_t kVersion = 1;
constexpr size_t kHeaderBytes = 24;
constexpr size_t kFamilyNameBytes = 48;
constexpr size_t kFaceNameBytes = 48;
constexpr size_t kFaceFileBytes = 160;
constexpr size_t kFaceScalarBytes = 10;  // styleFlags, faceIndex, fileSize, mtime
constexpr size_t kFaceRecordBytes = kFaceNameBytes + kFaceFileBytes + kFaceScalarBytes;
constexpr uint8_t kMaxFamilies = 32;
constexpr uint8_t kMaxFaces = 4;
constexpr uint32_t kBackendTagFt = 0x46545531u;   // FTU1
constexpr uint32_t kBackendTagStb = 0x53544231u;  // STB1
// Bump on any scanFonts/refineStyles rule change that can alter the manifest
// for the same tree metadata (style inference, role tie-breaks, extensions).
constexpr uint32_t kRefineRulesVersion = 1;

constexpr size_t kOffMagic = 0;
constexpr size_t kOffVersion = 4;
constexpr size_t kOffPolicyTag = 8;
constexpr size_t kOffFingerprint = 12;
constexpr size_t kOffChecksum = 16;
constexpr size_t kOffFamilyCount = 20;

struct Header {
  uint32_t policyTag = 0;
  uint32_t fingerprint = 0;
  uint32_t checksum = 0;
  uint8_t familyCount = 0;
};

struct FaceScalars {
  uint8_t styleFlags = 0;
  uint8_t faceIndex = 0;
  uint32_t fileSize = 0;
  uint32_t mtime = 0;
};

constexpr uint32_t payloadSeed() { return 0x811C9DC5u; }

constexpr uint32_t foldByte(uint32_t hash, uint8_t value) {
  hash ^= value;
  return hash * 0x01000193u;
}

constexpr uint32_t foldBytes(uint32_t hash, const uint8_t* data, size_t len) {
  for (size_t i = 0; i < len; ++i) hash = foldByte(hash, data[i]);
  return hash;
}

constexpr uint32_t foldU32(uint32_t hash, uint32_t value) {
  for (unsigned i = 0; i < 4; ++i) hash = foldByte(hash, static_cast<uint8_t>(value >> (i * 8)));
  return hash;
}

constexpr uint32_t policyTag(const uint32_t backendTag) {
  uint32_t h = foldByte(payloadSeed(), static_cast<uint8_t>(kVersion & 0xFFu));
  h = foldByte(h, static_cast<uint8_t>(kVersion >> 8));
  h = foldByte(h, static_cast<uint8_t>(kRefineRulesVersion & 0xFFu));
  h = foldByte(h, static_cast<uint8_t>(kRefineRulesVersion >> 8));
  return foldU32(h, backendTag);
}

inline void putU16(uint8_t* out, const uint16_t value) {
  out[0] = static_cast<uint8_t>(value & 0xFFu);
  out[1] = static_cast<uint8_t>(value >> 8);
}

inline uint16_t getU16(const uint8_t* in) { return static_cast<uint16_t>(in[0] | (static_cast<uint16_t>(in[1]) << 8)); }

inline void putU32(uint8_t* out, const uint32_t value) {
  for (unsigned i = 0; i < 4; ++i) out[i] = static_cast<uint8_t>(value >> (i * 8));
}

inline uint32_t getU32(const uint8_t* in) {
  uint32_t value = 0;
  for (unsigned i = 0; i < 4; ++i) value |= static_cast<uint32_t>(in[i]) << (i * 8);
  return value;
}

inline bool encodeHeader(const Header& header, uint8_t (&out)[kHeaderBytes]) {
  for (size_t i = 0; i < kHeaderBytes; ++i) out[i] = 0;
  putU32(out + kOffMagic, kMagic);
  putU16(out + kOffVersion, kVersion);
  putU32(out + kOffPolicyTag, header.policyTag);
  putU32(out + kOffFingerprint, header.fingerprint);
  putU32(out + kOffChecksum, header.checksum);
  out[kOffFamilyCount] = header.familyCount;
  return getU32(out + kOffMagic) == kMagic && getU16(out + kOffVersion) == kVersion;
}

inline bool decodeHeader(const uint8_t (&in)[kHeaderBytes], Header& out) {
  if (getU32(in + kOffMagic) != kMagic || getU16(in + kOffVersion) != kVersion) return false;
  // Reserved bytes must stay zero: a non-zero tail is a foreign or torn file.
  if (in[kOffVersion + 2] != 0 || in[kOffVersion + 3] != 0 || in[kOffFamilyCount + 1] != 0 ||
      in[kOffFamilyCount + 2] != 0 || in[kOffFamilyCount + 3] != 0) {
    return false;
  }
  out.policyTag = getU32(in + kOffPolicyTag);
  out.fingerprint = getU32(in + kOffFingerprint);
  out.checksum = getU32(in + kOffChecksum);
  out.familyCount = in[kOffFamilyCount];
  return out.familyCount <= kMaxFamilies;
}

inline void encodeFaceScalars(const FaceScalars& scalars, uint8_t (&out)[kFaceScalarBytes]) {
  out[0] = scalars.styleFlags;
  out[1] = scalars.faceIndex;
  putU32(out + 2, scalars.fileSize);
  putU32(out + 6, scalars.mtime);
}

inline bool decodeFaceScalars(const uint8_t (&in)[kFaceScalarBytes], FaceScalars& out) {
  out.styleFlags = in[0];
  out.faceIndex = in[1];
  out.fileSize = getU32(in + 2);
  out.mtime = getU32(in + 6);
  return out.styleFlags <= 3;  // StyleNone | Bold | Italic | Bold|Italic
}

}  // namespace font_manifest
