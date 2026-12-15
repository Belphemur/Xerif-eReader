// Host synthetic benchmark for the wake -> first readable page stages mapped
// in docs/analysis/2026-12-13-wake-resume-stage-map.md. Real FreeInkBook /
// FreeInkFont code, host filesystem, no display and no network. Run manually:
//
//   cmake -S test -B build/wrb -G Ninja -DCROSSPOINT_BUILD_BENCH=ON
//   cmake --build build/wrb --target WakeResumeBench
//   build/wrb/wake_resume_bench/WakeResumeBench [epub] [reps]
//
// One warmup repetition per stage is discarded; each reported repetition
// returns its own steady-clock duration in microseconds. The `bench stage=`
// lines are the stable machine-readable output.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "../ScopedTempDir.h"
#include "BookArena.h"
#include "BookCatalog.h"
#include "FtFont.h"
#include "cache/PageCache.h"
#include "epub/PackageParsers.h"
#include "epub/ZipCatalog.h"
#include "layout/ChapterLayout.h"
#include "render/PageRenderer.h"

#ifndef TESTDATA_DIR
#define TESTDATA_DIR "."
#endif

namespace {

using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

using freeink::book::Arena;
using freeink::book::BookCatalog;
using freeink::book::BookSource;
using freeink::book::BookStatus;
using freeink::book::CacheStorage;
using freeink::book::ChapterLayout;
using freeink::book::FontChain;
using freeink::book::FrameFormat;
using freeink::book::FrameRotation;
using freeink::book::FrameTarget;
using freeink::book::LayoutParams;
using freeink::book::Page;
using freeink::book::PageCacheReader;
using freeink::book::PageCacheWriter;
using freeink::book::PageRenderer;
using freeink::book::PageSink;
using freeink::book::ZipCatalog;
using freeink::book::ZipEntry;
using freeink::font::FtFont;

int64_t nowUs() {
  return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

int64_t elapsedUs(const int64_t start) { return nowUs() - start; }

bool printStage(const char* name, const std::vector<int64_t>& samples) {
  if (samples.empty()) {
    std::printf("bench stage=%s FAILED\n", name);
    return false;
  }
  std::vector<int64_t> sorted = samples;
  std::sort(sorted.begin(), sorted.end());
  const size_t n = sorted.size();
  const int64_t median = n % 2 != 0 ? sorted[n / 2] : (sorted[n / 2 - 1] + sorted[n / 2]) / 2;
  std::printf("bench stage=%s median_us=%lld min_us=%lld max_us=%lld reps=%zu\n", name, static_cast<long long>(median),
              static_cast<long long>(sorted.front()), static_cast<long long>(sorted.back()), n);
  return true;
}

// Report one warmup-discarded repetition per measured call. A negative
// duration marks a failed operation; the stage name is printed as FAILED and
// the caller's failed flag is set so main() exits nonzero.
template <typename Fn>
bool runStage(const char* name, const int reps, Fn&& measure) {
  (void)measure();  // warmup: file cache, allocator and FT library are warm
  std::vector<int64_t> samples;
  for (int i = 0; i < reps; ++i) {
    const int64_t us = measure();
    if (us < 0) {
      printStage(name, {});
      return false;
    }
    samples.push_back(us);
  }
  return printStage(name, samples);
}

class FileSource final : public BookSource {
 public:
  static int kFclose(std::FILE* f) { return std::fclose(f); }

  explicit FileSource(const std::string& path) : f_(std::fopen(path.c_str(), "rb"), kFclose) {
    if (f_ == nullptr) return;
    if (std::fseek(f_.get(), 0, SEEK_END) != 0) {
      f_.reset();
      return;
    }
    const long end = std::ftell(f_.get());
    if (end < 0 || std::fseek(f_.get(), 0, SEEK_SET) != 0) {
      f_.reset();
      return;
    }
    size_ = static_cast<uint64_t>(end);
  }

  int32_t readAt(const uint64_t offset, void* dst, const uint32_t len) override {
    if (f_ == nullptr) return -1;
    if (std::fseek(f_.get(), static_cast<long>(offset), SEEK_SET) != 0) return -1;
    const size_t got = std::fread(dst, 1, len, f_.get());
    return std::ferror(f_.get()) ? -1 : static_cast<int32_t>(got);
  }

  uint64_t size() const override { return size_; }

 private:
  std::unique_ptr<std::FILE, int (*)(std::FILE*)> f_{nullptr, kFclose};
  uint64_t size_ = 0;
};

// Disk-backed CacheStorage: catalog and .fibp files live in a ScopedTempDir,
// so open() reads real files rather than an in-memory fake.
class FileCacheStorage final : public CacheStorage {
 public:
  explicit FileCacheStorage(const fs::path& dir) : dir_(dir) {}

  bool exists(const char* name) override {
    std::FILE* f = std::fopen(path(name).c_str(), "rb");
    if (f == nullptr) return false;
    std::fclose(f);
    return true;
  }

  bool remove(const char* name) override { return std::remove(path(name).c_str()) == 0; }

  int64_t fileSize(const char* name) override {
    std::FILE* f = std::fopen(path(name).c_str(), "rb");
    if (f == nullptr) return -1;
    if (std::fseek(f, 0, SEEK_END) != 0) {
      std::fclose(f);
      return -1;
    }
    const long size = std::ftell(f);
    std::fclose(f);
    return size < 0 ? -1 : static_cast<int64_t>(size);
  }

  int32_t readAt(const char* name, const uint32_t offset, void* dst, const uint32_t len) override {
    std::FILE* f = std::fopen(path(name).c_str(), "rb");
    if (f == nullptr) return -1;
    if (std::fseek(f, static_cast<long>(offset), SEEK_SET) != 0) {
      std::fclose(f);
      return -1;
    }
    const size_t got = std::fread(dst, 1, len, f);
    const bool failed = std::ferror(f) != 0;
    std::fclose(f);
    return failed ? -1 : static_cast<int32_t>(got);
  }

  bool beginWrite(const char* name) override {
    if (write_ != nullptr) return false;
    writeName_ = name;
    writePath_ = path(std::string(name) + ".tmp");
    write_ = std::fopen(writePath_.c_str(), "w+b");
    return write_ != nullptr;
  }

  bool write(const void* data, const uint32_t len) override {
    if (write_ == nullptr) return false;
    return std::fwrite(data, 1, len, write_) == len;
  }

  bool endWrite() override {
    if (write_ == nullptr) return false;
    const bool flushed = std::fflush(write_) == 0;
    std::fclose(write_);
    write_ = nullptr;
    if (!flushed || std::rename(writePath_.c_str(), path(writeName_.c_str()).c_str()) != 0) {
      std::remove(writePath_.c_str());
      return false;
    }
    return true;
  }

  int32_t readBackAt(const uint32_t offset, void* dst, const uint32_t len) override {
    if (write_ == nullptr || std::fflush(write_) != 0) return -1;
    const long cursor = std::ftell(write_);
    if (cursor < 0 || std::fseek(write_, static_cast<long>(offset), SEEK_SET) != 0) return -1;
    const size_t got = std::fread(dst, 1, len, write_);
    const bool failed = std::ferror(write_) != 0;
    std::fseek(write_, cursor, SEEK_SET);
    return failed ? -1 : static_cast<int32_t>(got);
  }

 private:
  std::string path(const char* name) const { return (dir_ / name).string(); }
  std::string path(const std::string& name) const { return (dir_ / name).string(); }

  fs::path dir_;
  std::FILE* write_ = nullptr;
  std::string writeName_;
  std::string writePath_;
};

std::vector<uint8_t> readFile(const char* path) {
  std::FILE* f = std::fopen(path, "rb");
  if (f == nullptr) return {};
  if (std::fseek(f, 0, SEEK_END) != 0) {
    std::fclose(f);
    return {};
  }
  const long len = std::ftell(f);
  if (len < 0 || std::fseek(f, 0, SEEK_SET) != 0) {
    std::fclose(f);
    return {};
  }
  std::vector<uint8_t> data(static_cast<size_t>(len));
  const size_t got = std::fread(data.data(), 1, data.size(), f);
  std::fclose(f);
  data.resize(got);
  return data;
}

// Opens the fixture EPUB once and picks its largest text spine item, the same
// chapter FibpLayoutBench uses as its layout workload.
class BookFixture {
 public:
  explicit BookFixture(const std::string& epubPath) : source_(epubPath) {
    if (source_.size() == 0) return;
    bookArenaBytes_.resize(256 * 1024);
    bookArena_ = Arena(bookArenaBytes_.data(), bookArenaBytes_.size());
    if (zip_.open(source_, bookArena_) != BookStatus::Ok) return;
    const ZipEntry* container = zip_.find("META-INF/container.xml");
    const char* opfPath = nullptr;
    std::vector<uint8_t> scratchBytes(64 * 1024);
    Arena scratch(scratchBytes.data(), scratchBytes.size());
    if (container == nullptr ||
        freeink::book::parseContainer(source_, *container, bookArena_, scratch, &opfPath) != BookStatus::Ok) {
      return;
    }
    char opfDir[256];
    freeink::book::dirName(opfPath, opfDir, sizeof(opfDir));
    const ZipEntry* opf = zip_.find(opfPath);
    freeink::book::PackageResult pkg;
    if (opf == nullptr ||
        freeink::book::parsePackage(source_, *opf, opfDir, bookArena_, scratch, &pkg) != BookStatus::Ok) {
      return;
    }
    uint32_t best = 0;
    for (size_t i = 0; i < pkg.spineCount; ++i) {
      const ZipEntry* e = zip_.find(pkg.manifest[pkg.spine[i]].href);
      if (e != nullptr && e->uncompressedSize > best) {
        best = e->uncompressedSize;
        entry_ = e;
        href_ = pkg.manifest[pkg.spine[i]].href;
        spineIndex_ = static_cast<uint16_t>(i);
      }
    }
  }

  BookSource& source() { return source_; }
  ZipCatalog& zip() { return zip_; }
  const ZipEntry* entry() const { return entry_; }
  const char* href() const { return href_.c_str(); }
  uint16_t spineIndex() const { return spineIndex_; }

 private:
  FileSource source_;
  std::vector<uint8_t> bookArenaBytes_;
  Arena bookArena_{};
  ZipCatalog zip_{};
  const ZipEntry* entry_ = nullptr;
  std::string href_;
  uint16_t spineIndex_ = 0;
};

// Renders the FIRST delivered page inside the sink callback: page runs point
// into layout scratch and are only valid for the duration of onPage().
class FirstPageSink final : public PageSink {
 public:
  FirstPageSink(FontChain& fonts, BookSource& source, const ZipCatalog& zip, Arena& scratch, const FrameTarget& target)
      : fonts_(fonts), source_(source), zip_(zip), scratch_(scratch), target_(target) {}

  bool onPage(const Page& page) override {
    rendered = true;
    runs = page.runCount;
    renderStatus = PageRenderer::render(page, fonts_, source_, zip_, scratch_, target_);
    return false;  // stop after the resume page; this is not a whole-chapter pass
  }

  bool rendered = false;
  uint16_t runs = 0;
  BookStatus renderStatus = BookStatus::Ok;

 private:
  FontChain& fonts_;
  BookSource& source_;
  const ZipCatalog& zip_;
  Arena& scratch_;
  FrameTarget target_;
};

}  // namespace

int main(int argc, char** argv) {
  const std::string epub =
      argc > 1 && argv[1][0] ? argv[1] : std::string(TESTDATA_DIR) + "/epubs/font-prewarm-benchmark.epub";
  const long parsedReps = argc > 2 ? std::strtol(argv[2], nullptr, 10) : 5;
  const int reps = parsedReps < 1 ? 1 : static_cast<int>(parsedReps);
  const char* atkinsonPath =
      TESTDATA_DIR "/fixtures/fonts/atkinson-hyperlegible-next/AtkinsonHyperlegibleNext-Regular.otf";
  const char* dejavuPath = TESTDATA_DIR "/../freeink-sdk/libs/font/FreeInkFont/test/fixtures/fonts/DejaVuSans.ttf";

  BookFixture book(epub);
  if (book.entry() == nullptr) {
    std::fprintf(stderr, "cannot open fixture: %s\n", epub.c_str());
    return 1;
  }
  const std::vector<uint8_t> atkinson = readFile(atkinsonPath);
  const std::vector<uint8_t> dejavu = readFile(dejavuPath);
  if (atkinson.empty() || dejavu.empty()) {
    std::fprintf(stderr, "cannot read fixture fonts: %s %s\n", atkinsonPath, dejavuPath);
    return 1;
  }

  ScopedTempDir cacheDir;
  FileCacheStorage cache(cacheDir.path());

  // Catalog stages: ZipCatalog reads the central directory directly;
  // BookCatalog reads its prebuilt compact index from the temp cache dir.
  FileSource catalogSource(epub);
  std::vector<uint8_t> scratchBytes(256 * 1024);
  std::vector<uint8_t> parseBytes(128 * 1024);
  Arena buildScratch(scratchBytes.data(), scratchBytes.size());
  Arena buildParse(parseBytes.data(), parseBytes.size());
  std::vector<int64_t> catalogBuild;
  const int64_t buildStart = nowUs();
  if (BookCatalog::build(catalogSource, cache, buildScratch, &buildParse) != BookStatus::Ok ||
      !cache.exists(BookCatalog::kCatalogName)) {
    std::fprintf(stderr, "catalog build failed: %s\n", epub.c_str());
    return 1;
  }
  catalogBuild.push_back(elapsedUs(buildStart));
  bool anyStageFailed = !printStage("catalog_build", catalogBuild);

  anyStageFailed |= !runStage("catalog_open_zip", reps, [&]() -> int64_t {
    std::vector<uint8_t> arenaBytes(256 * 1024);
    Arena arena(arenaBytes.data(), arenaBytes.size());
    ZipCatalog zip;
    const int64_t t0 = nowUs();
    const BookStatus st = zip.open(catalogSource, arena);
    const int64_t us = elapsedUs(t0);
    if (st != BookStatus::Ok || zip.find("META-INF/container.xml") == nullptr) return -1;
    return us;
  });

  std::vector<uint8_t> catalogArenaBytes(512 * 1024);
  std::vector<uint8_t> catalogScratchBytes(64 * 1024);
  anyStageFailed |= !runStage("catalog_open_book", reps, [&]() -> int64_t {
    Arena bookArena(catalogArenaBytes.data(), catalogArenaBytes.size());
    Arena scratch(catalogScratchBytes.data(), catalogScratchBytes.size());
    BookCatalog catalog;
    const int64_t t0 = nowUs();
    const BookStatus st = catalog.open(catalogSource, cache, bookArena, scratch);
    const int64_t us = elapsedUs(t0);
    if (st != BookStatus::Ok || catalog.spineCount() == 0) return -1;
    return us;
  });

  // One warm face, reused by both the fibp build and the first-page pass.
  // The face-load stage below deliberately constructs fresh faces per rep.
  FtFont layoutFace;
  if (!layoutFace.init(atkinson.data(), static_cast<uint32_t>(atkinson.size()), 18)) {
    std::fprintf(stderr, "FtFont init failed: %s\n", atkinsonPath);
    return 1;
  }
  FontChain layoutFonts;
  layoutFonts.add(&layoutFace, freeink::book::StyleNone);

  anyStageFailed |= !runStage("font_face_load", reps, [&]() -> int64_t {
    FtFont faceA;
    FtFont faceB;
    const int64_t t0 = nowUs();
    const bool okA = faceA.init(atkinson.data(), static_cast<uint32_t>(atkinson.size()), 18);
    const bool okB = faceB.init(dejavu.data(), static_cast<uint32_t>(dejavu.size()), 18);
    const int64_t us = elapsedUs(t0);
    return okA && okB ? us : -1;
  });

  LayoutParams params;
  params.pageWidth = 480;
  params.pageHeight = 800;
  params.baseSizePx = 18;
  params.font = &layoutFonts;
  const uint32_t generation = freeink::book::layoutGenerationHash(params, 0x57414B45u);
  char cacheName[64];
  if (!freeink::book::pageCacheName(book.spineIndex(), generation, cacheName, sizeof(cacheName))) {
    std::fprintf(stderr, "pageCacheName failed\n");
    return 1;
  }

  // Warm-up build + timed builds: a fresh .fibp per repetition, followed by
  // the wake-path stage of interest — open() on each finished warm cache.
  std::vector<int64_t> buildSamples;
  std::vector<int64_t> openSamples;
  uint32_t builtPages = 0;
  auto buildFibp = [&](const uint16_t spineIndex) -> int64_t {
    std::vector<uint8_t> writerBytes(256 * 1024);
    std::vector<uint8_t> layoutBytes(256 * 1024);
    std::vector<uint8_t> parseArenaBytes(128 * 1024);
    Arena writerArena(writerBytes.data(), writerBytes.size());
    Arena scratch(layoutBytes.data(), layoutBytes.size());
    Arena parseArena(parseArenaBytes.data(), parseArenaBytes.size());
    PageCacheWriter writer;
    char timedName[64];
    if (!freeink::book::pageCacheName(spineIndex, generation, timedName, sizeof(timedName))) return -1;
    const int64_t t0 = nowUs();
    if (!writer.begin(cache, timedName, generation, writerArena)) return -1;
    uint32_t pages = 0;
    uint32_t chars = 0;
    const BookStatus st = ChapterLayout::layout(book.source(), book.zip(), *book.entry(), book.href(), params, scratch,
                                                writer, &pages, &chars, &parseArena);
    if (st != BookStatus::Ok) return -1;
    writer.setTotalChars(chars);
    if (!writer.finish() || writer.pageCount() == 0) return -1;
    builtPages = writer.pageCount();
    return elapsedUs(t0);
  };
  auto openFibp = [&](const char* name) -> int64_t {
    std::vector<uint8_t> readerBytes(64 * 1024);
    Arena readerArena(readerBytes.data(), readerBytes.size());
    PageCacheReader reader;
    const int64_t t0 = nowUs();
    const BookStatus st = reader.open(cache, name, generation, readerArena);
    const int64_t us = elapsedUs(t0);
    if (st != BookStatus::Ok || reader.pageCount() != builtPages) return -1;
    return us;
  };

  if (buildFibp(book.spineIndex()) < 0 || openFibp(cacheName) < 0) {
    std::fprintf(stderr, "warm fibp build/open failed: %s\n", cacheName);
    return 1;
  }
  for (int i = 0; i < reps; ++i) {
    const uint16_t index = static_cast<uint16_t>(book.spineIndex() + 1 + i);
    char name[64];
    if (!freeink::book::pageCacheName(index, generation, name, sizeof(name))) return 1;
    const int64_t buildUs = buildFibp(index);
    const int64_t openUs = buildUs < 0 ? -1 : openFibp(name);
    if (buildUs < 0 || openUs < 0) {
      std::fprintf(stderr, "fibp build/open failed: %s\n", name);
      return 1;
    }
    buildSamples.push_back(buildUs);
    openSamples.push_back(openUs);
  }
  anyStageFailed |= !printStage("fibp_build", buildSamples);
  anyStageFailed |= !printStage("fibp_cache_open", openSamples);

  // Resume-chapter equivalent: open chapter cache, lay out + render its first
  // page. Here the face is already warm, so this isolates layout/paint cost.
  std::vector<uint8_t> framebuffer(static_cast<size_t>(params.pageWidth) * params.pageHeight / 8);
  const FrameTarget target{framebuffer.data(),         params.pageWidth,
                           params.pageHeight,          static_cast<int16_t>(params.pageWidth / 8),
                           FrameFormat::Mono1Dithered, FrameRotation::None};
  anyStageFailed |= !runStage("first_page_layout", reps, [&]() -> int64_t {
    std::fill(framebuffer.begin(), framebuffer.end(), 0xFF);
    std::vector<uint8_t> layoutBytes(256 * 1024);
    std::vector<uint8_t> parseArenaBytes(128 * 1024);
    std::vector<uint8_t> renderBytes(128 * 1024);
    Arena scratch(layoutBytes.data(), layoutBytes.size());
    Arena parseArena(parseArenaBytes.data(), parseArenaBytes.size());
    Arena renderScratch(renderBytes.data(), renderBytes.size());
    FirstPageSink sink(layoutFonts, book.source(), book.zip(), renderScratch, target);
    const int64_t t0 = nowUs();
    const BookStatus st = ChapterLayout::layout(book.source(), book.zip(), *book.entry(), book.href(), params, scratch,
                                                sink, nullptr, nullptr, &parseArena);
    const int64_t us = elapsedUs(t0);
    if (st != BookStatus::Ok || !sink.rendered || sink.renderStatus != BookStatus::Ok || sink.runs == 0) return -1;
    return us;
  });
  size_t inkBits = 0;
  for (const uint8_t byte : framebuffer) {
    for (int bit = 0; bit < 8; ++bit) {
      if ((byte & (0x80u >> bit)) == 0) ++inkBits;
    }
  }

  std::printf("fixture: epub=%s chapter=%s spine=%u pages=%u font=%s ink_bits=%zu\n", epub.c_str(), book.href(),
              static_cast<unsigned>(book.spineIndex()), builtPages, atkinsonPath, inkBits);
  return anyStageFailed ? 1 : 0;
}
