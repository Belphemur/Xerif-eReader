#pragma once

// Content-keyed hint-probe verdict record. The loader keeps one successful
// measurement across chip resets so an unchanged family is not re-measured on
// every deep-sleep wake. The key is the exact face fingerprint already used by
// BookFontLoader::reuseHintVerdicts(); this record only gives that in-memory
// verdict a durable home. A policy tag invalidates it when the measurement
// rules change.

#include <cstddef>
#include <cstdint>

namespace hint_verdict {

constexpr char kFilePath[] = "/.crosspoint/font_hint_verdict.bin";
constexpr char kTempFilePath[] = "/.crosspoint/font_hint_verdict.bin.tmp";
constexpr uint32_t kMagic = 0x48565244u;  // "HVRD"
constexpr uint16_t kVersion = 1;
constexpr size_t kRecordBytes = 24;

// Little-endian layout:
//   magic u32 | version u32 | key u32 | policyTag u32 | checksum u32 |
//   sizePt u16 | mask u8 | reserved u8
constexpr size_t kOffMagic = 0;
constexpr size_t kOffVersion = 4;
constexpr size_t kOffKey = 8;
constexpr size_t kOffPolicyTag = 12;
constexpr size_t kOffChecksum = 16;
constexpr size_t kOffSizePt = 20;
constexpr size_t kOffMask = 22;
constexpr size_t kOffReserved = 23;
constexpr uint8_t kValidMaskBits = 0x0Fu;  // four face slots

struct Record {
  uint32_t key = 0;
  uint32_t policyTag = 0;
  uint16_t sizePt = 0;
  uint8_t mask = 0;
};

constexpr uint32_t foldU32(const uint32_t h, const uint32_t value) {
  uint32_t out = h;
  for (unsigned i = 0; i < 4; ++i) {
    out ^= (value >> (i * 8)) & 0xFFu;
    out *= 0x01000193u;
  }
  return out;
}

// Validity only: a changed consumer/probe stack budget, probe size, hint mode,
// stress glyph set/geometry or backend identity must force a fresh
// measurement. This never loosens the face fingerprint key — it can only make
// a stored verdict unavailable.
constexpr uint32_t policyTag(const uint32_t consumerStackBytes, const uint32_t budgetBytes,
                             const uint32_t probeStackBytes, const uint32_t hinting, const uint32_t interpreterVersion,
                             const uint32_t backendTag, const uint32_t probeInitialSizePx,
                             const uint32_t probeStressHash) {
  uint32_t h = foldU32(foldU32(foldU32(foldU32(foldU32(0x811C9DC5u, consumerStackBytes), budgetBytes), probeStackBytes),
                               (hinting << 8) | interpreterVersion),
                       backendTag);
  h = foldU32(h, probeInitialSizePx);
  return foldU32(h, probeStressHash);
}

// Integrity over every stored field except the checksum itself (magic/version
// are fixed constants folded in too, so any single-byte change is rejected).
constexpr uint32_t checksumOf(const Record& rec) {
  uint32_t h = foldU32(0x811C9DC5u, kMagic);
  h = foldU32(h, kVersion);
  h = foldU32(h, rec.key);
  h = foldU32(h, rec.policyTag);
  h = foldU32(h, static_cast<uint32_t>(rec.sizePt) | (static_cast<uint32_t>(rec.mask) << 16));
  return h;
}

inline void putU32(uint8_t* out, const uint32_t value) {
  for (unsigned i = 0; i < 4; ++i) out[i] = static_cast<uint8_t>(value >> (i * 8));
}

inline uint32_t getU32(const uint8_t* in) {
  uint32_t value = 0;
  for (unsigned i = 0; i < 4; ++i) value |= static_cast<uint32_t>(in[i]) << (i * 8);
  return value;
}

inline bool encode(const Record& rec, uint8_t (&out)[kRecordBytes]) {
  for (size_t i = 0; i < kRecordBytes; ++i) out[i] = 0;
  putU32(out + kOffMagic, kMagic);
  putU32(out + kOffVersion, kVersion);
  putU32(out + kOffKey, rec.key);
  putU32(out + kOffPolicyTag, rec.policyTag);
  putU32(out + kOffChecksum, checksumOf(rec));
  out[kOffSizePt] = static_cast<uint8_t>(rec.sizePt & 0xFFu);
  out[kOffSizePt + 1] = static_cast<uint8_t>(rec.sizePt >> 8);
  out[kOffMask] = rec.mask;
  return getU32(out + kOffMagic) == kMagic && getU32(out + kOffVersion) == kVersion;
}

inline bool decode(const uint8_t (&in)[kRecordBytes], Record& out) {
  if (getU32(in + kOffMagic) != kMagic || getU32(in + kOffVersion) != kVersion || in[kOffReserved] != 0) return false;
  out.key = getU32(in + kOffKey);
  out.policyTag = getU32(in + kOffPolicyTag);
  out.sizePt = static_cast<uint16_t>(in[kOffSizePt] | (static_cast<uint16_t>(in[kOffSizePt + 1]) << 8));
  out.mask = in[kOffMask];
  if (getU32(in + kOffChecksum) != checksumOf(out)) return false;
  // A zero key is the loader's "no verdict" sentinel; never restore one.
  if (out.key == 0) return false;
  // Only the four face slots exist; any higher bit is a corrupt/foreign mask.
  return (out.mask & static_cast<uint8_t>(~kValidMaskBits)) == 0;
}

}  // namespace hint_verdict
