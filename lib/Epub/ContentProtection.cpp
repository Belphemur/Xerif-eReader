// SD/HAL binding for the content-protection read path.
//
// The ContentProtection SDK lib is storage-agnostic (it works against a
// ByteSource). This file is the firmware-side glue that backs that seam with
// the device's SD storage: a HalStorage-backed ByteSource and the
// openProtectedBook() entry point the reader calls. The book's content key
// comes from its device-wrapped "<book>.key" (BookKey.h), written when the
// book was fulfilled; the reader carries no rights or account scheme.

#include <Arduino.h>
#include <ByteSource.h>
#include <ContentProtection.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <MemoryManager.h>
#include <ProtectedBook.h>
#include <TrustedTime.h>
#include <WolfsslCrypto.h>
#include <Zip.h>
#include <ZipFile.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <cstring>
#include <mutex>

#include "BookKey.h"
#include "Epub/parsers/EncryptionManifestProbe.h"

namespace freeink {
namespace content {

namespace {

// One shared crypto backend for the whole read path.
WolfsslCrypto& crypto() {
  static WolfsslCrypto instance;
  return instance;
}

void reclaimContentCaches() {
  // miniz needs a contiguous inflate state plus stream buffers and metadata.
  // ensureFree() checks total bytes and cannot detect a fragmented heap.
  constexpr size_t CONTENT_WORKING_SET = 64 * 1024;
  const size_t before = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (before >= CONTENT_WORKING_SET) return;
  freeink::MemoryManager::instance().clearCaches();
  LOG_DBG("CPRO", "Cache reclaim: max_block=%u -> %u, free=%u", static_cast<unsigned>(before),
          static_cast<unsigned>(ESP.getMaxAllocHeap()), static_cast<unsigned>(ESP.getFreeHeap()));
}

// ByteSource over an SD file (read-only). One open handle per instance.
class SdByteSource : public ByteSource {
 public:
  explicit SdByteSource(std::string path) : path_(std::move(path)) {}
  bool open() {
    file_ = Storage.open(path_.c_str(), O_RDONLY);
    return file_ && file_.isOpen();
  }
  // Open once, then reuse across reads — decrypting a book faults many entries.
  bool ensureOpen() { return (file_ && file_.isOpen()) || open(); }
  int32_t readAt(uint64_t offset, void* dst, uint32_t len) override {
    if (!file_ || !file_.seek64(offset)) return -1;
    return file_.read(dst, len);
  }
  uint64_t size() const override { return file_ ? file_.fileSize64() : 0; }

 private:
  std::string path_;
  mutable HalFile file_;
};

void wipeBytes(uint8_t* p, size_t len) {
  volatile uint8_t* out = p;
  while (len-- != 0) *out++ = 0;
}

#if defined(CROSSPOINT_TTF_READER)
struct RegionCollector {
  ProtectedBook::CipherRegion* out;
  size_t capacity;
  size_t used = 0;
  bool overflow = false;
};

void collectCipherRegion(void* ctx, const ProtectedBook::CipherRegion& region) {
  auto* collector = static_cast<RegionCollector*>(ctx);
  if (collector->used < collector->capacity) {
    collector->out[collector->used++] = region;
  } else {
    collector->overflow = true;
  }
}
#endif  // CROSSPOINT_TTF_READER

#if defined(CONFIG_IDF_TARGET_ESP32C3) && CONFIG_IDF_TARGET_ESP32C3
constexpr uint32_t kByteDecryptChunk = 512;
#else
constexpr uint32_t kByteDecryptChunk = 2048;
#endif
static_assert(kByteDecryptChunk % 16 == 0, "CBC chunks must contain whole AES blocks");
// IV | ciphertext | plaintext. Owned by the decryptor session instead of a
// task frame: the S3 frame needs 4,112 B and the C3 frame 1,040 B.
constexpr size_t kByteDecryptScratchBytes = 16 + 2 * static_cast<size_t>(kByteDecryptChunk);

// Adapts an opened ProtectedBook to the reader-facing access interface and
// owns the byte-level view used by the TTF BookSource adapter. The ctx handed
// out below is this object: Epub owns it and destroys it after TtfBookRuntime.
class ProtectedBookDecryptor : public ContentDecryptor {
 public:
  ProtectedBookDecryptor(std::string epubPath, std::unique_ptr<ProtectedBook> book, const uint8_t* key, size_t keyLen,
                         std::unique_ptr<ProtectedBook::CipherRegion[]> regions, size_t regionCount, PoolBytes scratch)
      : source_(std::move(epubPath)),
        book_(std::move(book)),
        keyLen_(keyLen),
        regions_(std::move(regions)),
        regionCount_(regionCount),
        scratch_(std::move(scratch)) {
    std::memcpy(key_, key, keyLen);
  }
  ~ProtectedBookDecryptor() override {
    wipeBytes(key_, sizeof(key_));
    if (scratch_) wipeBytes(scratch_.get(), kByteDecryptScratchBytes);
  }

  bool isEncrypted(const std::string& itemPath) const override { return book_->isEncrypted(itemPath); }

  size_t decryptedSize(const std::string& itemPath) const override { return book_->decryptedSize(itemPath); }

  bool decryptToSink(const std::string& itemPath, ContentChunkSink sink, void* context) override {
    // Reuse one open SD handle for the whole reader session rather than
    // reconstructing and reopening it per encrypted entry.
    std::lock_guard<std::mutex> lock(ioMux_);
    if (!source_.ensureOpen()) return false;
    reclaimContentCaches();
    // A sink that refuses data ends the read early. The caller knows whether that is an error, so only
    // source failures are logged here.
    struct SinkState {
      ContentChunkSink sink;
      void* context;
      bool refused;
    } state{sink, context, false};
    auto forward = [](void* ctx, const uint8_t* data, size_t size) {
      auto* target = static_cast<SinkState*>(ctx);
      target->refused = !target->sink(target->context, data, size);
      return !target->refused;
    };
    if (!book_->decryptEntryToSink(source_, crypto(), itemPath, forward, &state)) {
      if (state.refused) return false;
      LOG_ERR("CPRO", "Decrypt failed: %s (%s), free=%u max_block=%u", itemPath.c_str(), book_->lastError().c_str(),
              static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()));
      return false;
    }
    return true;
  }

  ContentByteDecryptFn byteDecryptFn() const override { return &byteDecryptThunk; }
  void* byteDecryptContext() const override { return const_cast<ProtectedBookDecryptor*>(this); }

 private:
  // The stored IV occupies the first 16 bytes of an encrypted ZIP entry, so
  // the engine's compressed window is the ciphertext shifted left by one
  // block: plaintext block k sits at ivOffset + 16k, its cipher block at
  // ivOffset + 16(k+1), and its IV at ivOffset + 16k (the stored IV for k=0,
  // otherwise the previous cipher block). File offsets and size stay raw;
  // only the last 16 bytes of the blob carry padding the engine ignores.
  bool decryptBytes(uint64_t offset, uint32_t len, uint8_t* buf) {
    if (buf == nullptr || len == 0) return true;
    if (!scratch_) return false;
    uint8_t* scratch = scratch_.get();
    std::lock_guard<std::mutex> lock(ioMux_);
    if (!source_.ensureOpen()) return false;
    const uint64_t end = offset + len;

    // regions_ is sorted by ivOffset. Start at the last region whose IV is
    // before the window (which may still overlap it), then stop at the first
    // region beyond it — no linear walk over earlier books' entries.
    size_t i = 0;
    {
      size_t lo = 0;
      size_t hi = regionCount_;
      while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (regions_[mid].ivOffset < offset) {
          lo = mid + 1;
        } else {
          hi = mid;
        }
      }
      i = lo > 0 ? lo - 1 : 0;
    }
    for (; i < regionCount_; ++i) {
      const auto& region = regions_[i];
      const uint64_t plainStart = region.ivOffset;
      const uint64_t plainEnd = plainStart + region.cipherBytes;
      if (plainEnd <= offset) continue;
      if (plainStart >= end) break;
      uint64_t block = plainStart;
      if (offset > plainStart) block += ((offset - plainStart) / 16) * 16;
      while (block < plainEnd && block < end) {
        // Decrypted bytes map back to source positions starting at `block`;
        // the raw ciphertext they came from starts 16 bytes later.
        const uint64_t cipherAvail = plainEnd - block;
        const uint64_t need = std::min<uint64_t>(end, plainEnd) - block;
        uint32_t chunk = static_cast<uint32_t>(((need + 15) / 16) * 16);
        if (chunk > kByteDecryptChunk) chunk = kByteDecryptChunk;
        if (chunk > cipherAvail) chunk = static_cast<uint32_t>(cipherAvail);
        if (chunk == 0) break;
        uint32_t got = 0;
        while (got < 16 + chunk) {
          const int32_t n = source_.readAt(block + got, scratch + got, 16 + chunk - got);
          if (n <= 0) {
            LOG_ERR("CPRO", "Byte decrypt read failed at %llu", static_cast<unsigned long long>(block));
            return false;
          }
          got += static_cast<uint32_t>(n);
        }
        uint8_t* plain = scratch + 16 + kByteDecryptChunk;
        const bool ok = region.aes256 ? crypto().aes256CbcDecrypt(key_, scratch, scratch + 16, chunk, plain)
                                      : crypto().aes128CbcDecrypt(key_, scratch, scratch + 16, chunk, plain);
        if (!ok) {
          LOG_ERR("CPRO", "Byte decrypt failed at %llu", static_cast<unsigned long long>(block));
          return false;
        }
        const uint64_t from = std::max<uint64_t>(offset, block);
        const uint64_t to = std::min<uint64_t>(end, block + chunk);
        if (from < to) {
          std::memcpy(buf + static_cast<size_t>(from - offset), plain + static_cast<size_t>(from - block),
                      static_cast<size_t>(to - from));
        }
        block += chunk;
      }
    }
    return true;
  }

  static bool byteDecryptThunk(void* ctx, uint64_t offset, uint32_t len, uint8_t* buf) {
    return static_cast<ProtectedBookDecryptor*>(ctx)->decryptBytes(offset, len, buf);
  }

  // One mutex protects both the shared SD handle and the shared crypto
  // backend: the predecode worker and the loop task decrypt concurrently.
  SdByteSource source_;
  std::unique_ptr<ProtectedBook> book_;
  uint8_t key_[bookkey::MAX_KEY_LEN] = {};
  size_t keyLen_ = 0;
  std::unique_ptr<ProtectedBook::CipherRegion[]> regions_;
  size_t regionCount_ = 0;
  PoolBytes scratch_;
  std::mutex ioMux_;
};

}  // namespace

std::unique_ptr<ContentDecryptor> openProtectedBook(const std::string& epubPath, std::string& err) {
  err.clear();
  // Heap at open for crash reports: free vs largest block tells fragmentation
  // (largest collapses) from a leak.
  LOG_INF("CPRO", "open: free=%u max_block=%u", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

  // The reader's ZIP lookup scans without retaining a directory index.
  size_t manifestSize = 0;
  const bool manifestFound = ZipFile(epubPath).getInflatedFileSize("META-INF/encryption.xml", &manifestSize);
#if LOG_LEVEL >= 2
  if (!manifestFound) {
    LOG_ERR("CPRO", "encryption.xml probe failed (dev diag; unencrypted books exit silently here): path=%s",
            epubPath.c_str());
  }
#endif
  if (!manifestFound) return nullptr;
  {
    EncryptionManifestProbe manifest;
    if (!manifest.setup() || !ZipFile(epubPath).readFileToStream("META-INF/encryption.xml", manifest, 512) ||
        !manifest.finish()) {
      LOG_ERR("CPRO", "Cannot read encryption manifest");
      err = "cannot read encryption manifest";
      return nullptr;
    }
    if (!manifest.needsProtectionCheck()) return nullptr;
  }

  SdByteSource source(epubPath);
  reclaimContentCaches();
  ZipScan scan;
  if (!source.open() || !scan.open(source)) {
    LOG_ERR("CPRO", "Cannot index protected container");
    err = "cannot index protected content";
    return nullptr;
  }

  auto book = makeUniqueNoThrow<ProtectedBook>();
  if (!book) {
    err = "out of memory";
    return nullptr;
  }
  if (!book->openFromScan(source, std::move(scan))) {
    LOG_ERR("CPRO", "Manifest open failed: %s", book->lastError().c_str());
    err = "cannot open protected content";
    return nullptr;
  }
  // An encryption manifest containing only font obfuscation does not require
  // this read path; let the reader open it normally.
  if (!book->isProtected()) return nullptr;

  uint8_t key[bookkey::MAX_KEY_LEN] = {};
  struct KeyWipe {
    uint8_t* key;
    size_t len;
    ~KeyWipe() { wipeBytes(key, len); }
  } keyWipe{key, sizeof(key)};
  int64_t expiresAt = 0;
  const size_t keyLen = bookkey::read(epubPath, key, &expiresAt);
  if (keyLen == 0) {
    err = "no content key for this book";
    return nullptr;
  }
  book->setContentKey(key, keyLen);

  // Loan enforcement. The clock is a persisted monotonic floor (TrustedTime):
  // it can lag real time while the device sat powered off, but can never be
  // rolled back — staying offline delays the due date at most by the
  // powered-off gap, it does not suspend it. A book carrying a due date with
  // no trustworthy clock at all fails closed rather than open.
  // Exact err strings below are matched by the reader for the user message.
  if (expiresAt != 0) {
    const int64_t now = trustedtime::trustedNow();
    if (now == 0) {
      err = "loan date unverified";
      return nullptr;
    }
    if (now > expiresAt) {
      err = "access expired";
      return nullptr;
    }
  }

#if defined(CROSSPOINT_TTF_READER)
  // Map the encrypted byte ranges once at open. One 24-byte record per
  // encrypted entry; the sorted table is read-only for the rest of the
  // session and freed with the decryptor. Only the TTF/FIBP byte seam reads
  // this table; the legacy path decrypts entries through decryptToSink().
  const size_t regionCount = book->encryptedEntryCount();
  if (regionCount == 0) {
    LOG_ERR("CPRO", "Protected book has no encrypted byte ranges");
    err = "cannot map protected content";
    return nullptr;
  }
  auto regions = makeUniqueNoThrow<ProtectedBook::CipherRegion[]>(regionCount);
  if (!regions) {
    err = "out of memory";
    return nullptr;
  }
  RegionCollector collector{regions.get(), regionCount, 0};
  if (!book->enumerateCipherRegions(source, collectCipherRegion, &collector) || collector.overflow ||
      collector.used != regionCount) {
    LOG_ERR("CPRO", "Cannot map encrypted byte ranges");
    err = "cannot map protected content";
    return nullptr;
  }
  std::sort(regions.get(), regions.get() + regionCount,
            [](const ProtectedBook::CipherRegion& a, const ProtectedBook::CipherRegion& b) {
              return a.ivOffset < b.ivOffset;
            });
  LOG_DBG("CPRO", "Byte seam: %u encrypted ranges", static_cast<unsigned>(regionCount));

  // One bounded scratch buffer per session, checked at open. poolMakeBytes
  // uses PSRAM on PSRAM boards and the checked heap on the C3; neither path
  // puts the 1-4 KiB working set on a reader or worker stack.
  PoolBytes scratch = poolMakeBytes(kByteDecryptScratchBytes);
  if (!scratch) {
    err = "out of memory";
    return nullptr;
  }
  auto decryptor = makeUniqueNoThrow<ProtectedBookDecryptor>(epubPath, std::move(book), key, keyLen, std::move(regions),
                                                             regionCount, std::move(scratch));
#else
  // Non-TTF builds have no byte-seam consumer: skip the region enumeration
  // and the 1-4 KiB scratch so a legacy-readable book is not rejected by
  // setup it can never use.
  auto decryptor = makeUniqueNoThrow<ProtectedBookDecryptor>(
      epubPath, std::move(book), key, keyLen, std::unique_ptr<ProtectedBook::CipherRegion[]>(), 0, PoolBytes());
#endif
  if (!decryptor) err = "out of memory";
  return decryptor;
}

}  // namespace content
}  // namespace freeink
