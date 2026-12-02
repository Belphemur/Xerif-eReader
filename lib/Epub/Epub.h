#pragma once

#include <ContentProtection.h>
#include <Memory.h>
#include <Print.h>
#include <ZipFile.h>

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "Epub/BookMetadataCache.h"
#include "Epub/css/CssParser.h"

class Epub {
 public:
  struct SyncMetadata {
    std::string isbn;
    std::string asin;
    std::string series;
    std::optional<float> seriesIndex;
  };

 private:
  // the ncx file (EPUB 2)
  std::string tocNcxItem;
  // the nav file (EPUB 3)
  std::string tocNavItem;
  // where is the EPUBfile?
  std::string filepath;
  // the base path for items in the EPUB file
  std::string contentBasePath;
  // Uniq cache key based on filepath
  std::string cachePath;
  // Spine and TOC cache
  std::unique_ptr<BookMetadataCache> bookMetadataCache;
  // CSS parser for styling
  std::unique_ptr<CssParser> cssParser;
  // CSS files
  std::vector<std::string> cssFiles;
  // Optional encrypted-entry accessor. Entries are decoded in memory and stay
  // encrypted at rest. Null when the accessor is not needed or unavailable.
  // Shared with the FIBP worker: its callback ctx must outlive a wedged
  // worker that was intentionally released alive at teardown.
  std::shared_ptr<freeink::content::ContentDecryptor> decryptor;
  // User-presentable reason the encrypted-entry accessor could not be opened.
  std::string protectionError;
  // Set by the thumb/cover generate calls (see lastThumbTemplate()).
  mutable std::string lastThumbTemplate_;

  bool findContentOpfFile(std::string* contentOpfFile, ZipFile* sharedZip = nullptr) const;
  bool parseContentOpf(BookMetadataCache::BookMetadata& bookMetadata, bool writeSpineEntries = true,
                       bool metadataOnly = false, ZipFile* sharedZip = nullptr, bool normalizeLookup = false,
                       bool* noCoverPathFound = nullptr);
  bool generateThumbBmpForCover(int height, const std::string& coverImageHref, bool sleepCoverCropped,
                                bool allowCombined = true) const;
  bool openProtection();
  bool parseTocNcxFile(ZipFile* sharedZip) const;
  bool parseTocNavFile(ZipFile* sharedZip) const;
  void discoverCssFilesFromZip(ZipFile* sharedZip = nullptr);
  CssParser::ParseResult parseCssFiles(CssParser::CacheStatus existingCacheStatus) const;

 public:
  explicit Epub(std::string filepath, const std::string& cacheDir);
  ~Epub() = default;
  std::string& getBasePath() { return contentBasePath; }
  bool load(bool buildIfMissing = true, bool skipLoadingCss = false);
  bool loadMetadata(std::string& title, std::string& author);
  bool loadSyncMetadata(SyncMetadata& metadata);
  bool clearCache() const;

  void setupCacheDir() const;
  const std::string& getCachePath() const;
  const std::string& getPath() const;
  // Empty unless the encrypted-entry accessor failed to open.
  const std::string& getProtectionError() const { return protectionError; }
  // Byte-level view of the same protected book for the TTF BookSource adapter.
  // Both pointers are null for plain books and stay valid while this Epub lives.
  freeink::content::ContentByteDecryptFn protectionByteDecrypt() const {
    return decryptor ? decryptor->byteDecryptFn() : nullptr;
  }
  void* protectionByteContext() const { return decryptor ? decryptor->byteDecryptContext() : nullptr; }
  // Shared owner for background readers; null for plain books.
  std::shared_ptr<freeink::content::ContentDecryptor> protectionDecryptor() const { return decryptor; }
  const std::string& getTitle() const;
  const std::string& getAuthor() const;
  const std::string& getLanguage() const;
  std::string getCoverBmpPath(bool cropped = false, bool originalThresholds = false) const;
  bool generateCoverBmp(bool cropped = false, bool originalThresholds = false) const;
  // The sleep cover geometry keys the combined cache's name (Amendment B.1)
  // — callers pass the sleep cover mode; lib code deliberately does not read
  // the settings store.
  std::string getThumbBmpPath(bool sleepCoverCropped) const;
  std::string getThumbBmpPath(int height) const;
  bool generateThumbBmp(int height, bool sleepCoverCropped) const;
  // Legacy-only fallback for the background regeneration worker: the
  // combined-cache attempt already failed once for this open.
  bool generateLegacyThumb(int height, bool sleepCoverCropped) const;
  // Locate the cover without building spine, TOC, or reading caches.
  bool generateThumbBmpFromSource(int height, bool sleepCoverCropped);
#ifdef BOARD_HAS_PSRAM
  // Combined cover cache (design Amendment B.1): ONE decode emits the
  // sectioned file (1-bit thumb + 2-bit cover) replacing cover_legacy_v3/
  // cover_original_v3/thumb_<h>. `thumbHeight` is the home-card height the
  // themes request; `cropped` is the sleep cover geometry. Returns false
  // for GIF-covered books (design decision 3: the GIF cover stays on the
  // legacy per-surface BMPs) and on any decode/storage failure — callers
  // fall back to the legacy BMP pair.
  bool generateCoverCache(int thumbHeight, bool cropped) const;
  std::string getCoverCachePath(int thumbHeight, bool cropped) const;
  // [HEIGHT]-substitutable template for the RecentBook cover path (the
  // same shape UITheme::getCoverThumbPath substitutes into).
  std::string getCoverCacheTemplate(bool cropped) const;
  // Accept only a usable thumb before returning from an existence check.
  // A stale invalid combined file is removed; an existing legacy thumb is
  // migrated when `allowMigration` and metadata are available, otherwise
  // kept as-is. Home passes false so it never decodes on the render path.
  // On true, lastThumbTemplate() names the shape that actually exists.
  bool ensureUsableThumb(int thumbHeight, bool cropped, bool allowMigration = true) const;
#endif
  // The thumb template the last generate* call actually produced (empty
  // before any generation on this instance): the combined cover cache on
  // PSRAM builds, the legacy thumb_[HEIGHT].bmp elsewhere or for
  // GIF-covered books. Callers that generate on a metadata-free instance
  // adopt it so their stored path matches the file on disk.
  std::string lastThumbTemplate() const;
  uint8_t* readItemContentsToBytes(const std::string& itemHref, size_t* size = nullptr,
                                   bool trailingNullByte = false) const;
  bool readItemContentsToStream(const std::string& itemHref, Print& out, size_t chunkSize,
                                bool allowEarlyStop = false) const;
  // Extract an item to a file on SD. On failure the partial file is removed.
  bool extractItemToFile(const std::string& itemHref, const std::string& destPath) const;
  // Inflate a ZIP item into a pool-backed buffer for PSRAM image staging.
  // Returns nullptr when the item is missing, larger than MAX_IMAGE_FILE_SIZE,
  // or the allocation fails. The caller falls back to the SD staging path.
  PoolBytes extractItemToPsram(const std::string& itemHref, size_t* size = nullptr) const;
#ifdef BOARD_HAS_PSRAM
  // PSRAM staging decode shared by cover and thumbnail generation: inflate the
  // cover image into a pool buffer, convert to 1-bit BMP at targetWidth×
  // targetHeight when oneBit, otherwise 2-bit display fit (targets ignored),
  // writing only the final BMP to bmpPath. Returns false (caller falls back to
  // the SD staging path) when the image is unsupported, oversized (>4 MB), or
  // the allocation/decode fails.
  bool generateBmpFromPsram(const std::string& coverImageHref, const std::string& bmpPath, bool oneBit, int targetWidth,
                            int targetHeight, bool crop, bool originalThresholds) const;
#endif
  bool getItemSize(const std::string& itemHref, size_t* size) const;
  // Best-effort relief for the render-path heap gate: drop the PSRAM ZIP
  // entry cache. On PSRAM boards this frees PSRAM (the entry map is
  // pool-allocated); on non-PSRAM boards there is no cache and this is a
  // no-op. Never blocks — safe to call from the render path.
  void unloadZipFileCache();
  BookMetadataCache::SpineEntry getSpineItem(int spineIndex) const;
  BookMetadataCache::TocEntry getTocItem(int tocIndex) const;
  int getSpineItemsCount() const;
  int getTocItemsCount() const;
  int getTocIndexForSpineIndex(int spineIndex) const;
  size_t getCumulativeSpineItemSize(int spineIndex) const;
  // First spine index whose cumulative size reaches `bytes`, or -1 past the end.
  int getSpineIndexForSize(size_t bytes) const;
  int getSpineIndexForTextReference() const;

  size_t getBookSize() const;
  float calculateProgress(int currentSpineIndex, float currentSpineRead) const;
  CssParser* getCssParser() const { return cssParser.get(); }
  int resolveHrefToSpineIndex(const std::string& href) const;

#ifdef BOARD_HAS_PSRAM
  // ZipFileCache: parse the ZIP central directory once and cache FileStatSlim
  // entries in PSRAM, avoiding repeated central-directory scans on every
  // getItemSize() / readItemContentsToStream() call.
  class ZipFileCache {
    ZipFile::FileStatSlimCache cache_;
    bool loaded_ = false;

   public:
    // Note: takes const std::string& (not const char*) because ZipFile stores
    // its filePath as a const std::string& member. A const char* here would force
    // a temporary std::string at the call site that dies at the end of the
    // full-expression, leaving ZipFile::filePath as a dangling reference.
    void load(const std::string& epubPath);
    // take std::string_view (no allocation) and compare to the map key directly.
    // The callers already have a normalized std::string in hand; passing it as a
    // view avoids the redundant FsHelpers::normalisePath() + std::string
    // allocation that was happening on every cache lookup (CodeRabbit IPV8;
    // AGENTS.md rule 4 prohibits std::string in hot paths).
    const ZipFile::FileStatSlim* get(std::string_view itemPath) const;
    // Drop one cached entry so the next read re-scans the ZIP central
    // directory. Used when a cached read fails (rare: shifted
    // localHeaderOffset, mid-stream inflate error). Does not invalidate
    // the whole cache — only the failing entry.
    void invalidate(std::string_view itemPath);
    // True if load() succeeded and the cache is populated. Callers must check
    // this before using the cache; a failed load leaves zipCache_ non-null but
    // empty, and a caller that iterates an empty cache (e.g. discoverCssFilesFromZip)
    // would skip the ZipFile fallback path and miss CSS files (CodeRabbit IPV2).
    bool isLoaded() const { return loaded_; }
    // Iterate the cache (PSRAM-backed on BOARD_HAS_PSRAM boards). Used by
    // discoverCssFilesFromZip to avoid opening a fresh ZipFile just to enumerate
    // paths. Returns a span-like pair (begin, end) of (path, FileStatSlim) entries.
    const ZipFile::FileStatSlimCache& cacheRef() const { return cache_; }
    // Drop every cached entry and mark the cache unloaded. After unload() the
    // cache behaves like a failed load: isLoaded() is false, get() misses, and
    // callers fall back to per-call central-directory scans. Nothing reloads
    // it until the next Epub open — this is the render-gate's one-shot relief
    // valve, so it must stay cheap and unconditional.
    void unload();
#ifdef BOARD_HAS_PSRAM
    // PSRAM deleter for the cache object itself: calls dtor + heap_caps_free
    // to match the placement cap used by the heap_caps_malloc in load().
    // CodeRabbit IPVX: default_delete would call `delete` on PSRAM memory,
    // which works in practice (ESP-IDF routes operator delete to
    // heap_caps_free) but is not type-safe.
    static void deleteSelfPsram(ZipFileCache* p);
#endif
  };
#ifdef BOARD_HAS_PSRAM
  // Function-pointer deleter for the unique_ptr<ZipFileCache> below. Using a
  // function pointer (not a lambda) keeps the unique_ptr type uniform across
  // boards and avoids the deleter-template-instantiation ambiguity that
  // blocked D.1 / D.4 (CodeRabbit IPVX, IPV-).
  using ZipFileCacheDeleter = void (*)(ZipFileCache*);
  static constexpr ZipFileCacheDeleter kZipFileCacheDeleter = &ZipFileCache::deleteSelfPsram;
  std::unique_ptr<ZipFileCache, ZipFileCacheDeleter> zipCache_{static_cast<ZipFileCache*>(nullptr),
                                                               kZipFileCacheDeleter};
#else
  std::unique_ptr<ZipFileCache> zipCache_;
#endif
  // PSRAM placement: ZipFileCache is a leaf type (no nested unique_ptr), so
  // the static_assert issue that blocked D.1 / D.4 does not apply. On X4 Pro
  // this places the cache object in PSRAM via a custom function-pointer
  // deleter that calls heap_caps_free (matches the placement cap), and the
  // entry map inside it is pool-allocated (nodes + key strings in PSRAM —
  // see ZipFile::FileStatSlimCache), so a populated cache costs no DRAM. On
  // non-PSRAM boards the deleter collapses to plain free() (heap_caps_free
  // handles cross-heap too, but the explicit branch keeps cppcheck happy).
#endif
};
