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
constexpr size_t kRecordBytes = 20;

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

// Validity only: a changed consumer/probe stack budget, probe size, hint mode
// or backend identity must force a fresh measurement. This never loosens the
// face fingerprint key — it can only make a stored verdict unavailable.
constexpr uint32_t policyTag(const uint32_t consumerStackBytes, const uint32_t budgetBytes,
                             const uint32_t probeStackBytes, const uint32_t hinting, const uint32_t interpreterVersion,
                             const uint32_t backendTag) {
  return foldU32(foldU32(foldU32(foldU32(foldU32(0x811C9DC5u, consumerStackBytes), budgetBytes), probeStackBytes),
                         (hinting << 8) | interpreterVersion),
                 backendTag);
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
  putU32(out, kMagic);
  putU32(out + 4, kVersion);
  putU32(out + 8, rec.key);
  putU32(out + 12, rec.policyTag);
  out[16] = static_cast<uint8_t>(rec.sizePt & 0xFFu);
  out[17] = static_cast<uint8_t>(rec.sizePt >> 8);
  out[18] = rec.mask;
  return getU32(out) == kMagic && getU32(out + 4) == kVersion;
}

inline bool decode(const uint8_t (&in)[kRecordBytes], Record& out) {
  if (getU32(in) != kMagic || getU32(in + 4) != kVersion || in[19] != 0) return false;
  out.key = getU32(in + 8);
  out.policyTag = getU32(in + 12);
  out.sizePt = static_cast<uint16_t>(in[16] | (static_cast<uint16_t>(in[17]) << 8));
  out.mask = in[18];
  // A zero key is the loader's "no verdict" sentinel; never restore one.
  return out.key != 0;
}

}  // namespace hint_verdict
