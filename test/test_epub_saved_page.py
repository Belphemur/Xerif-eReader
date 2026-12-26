"""Compile the production EPUB progress manager with storage stubs.

The fork replaced the reader's per-activity saveProgress() with the single
ProgressManager writer (PR #107); this harness drives that production writer
against the same saved-position scenarios upstream #4866 pins: a record that
could not be read stays on disk until the reader moves off its fallback page.
"""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

harness = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>

#include "ProgressManager.h"
#include "activities/reader/ProgressRecord.h"

extern unsigned long testClockMs;

static const std::string kBookDir = "/cache/book";
static const std::string kProgressPath = "/cache/book/progress.bin";

static std::string recordBytes(const bool hasOffset, const uint16_t spine, const uint16_t page,
                               const uint16_t pages, const uint32_t offset = 0) {
  uint8_t buf[progress_record::kSizeGeneration];
  const size_t n = progress_record::encode(hasOffset, /*hasGeneration=*/false, spine, page, pages, offset, 0, 0,
                                           buf, sizeof(buf));
  assert(n != 0);
  return std::string(reinterpret_cast<const char*>(buf), n);
}

static std::string recordGen(const uint16_t spine, const uint16_t page, const uint16_t pages,
                             const uint32_t charOffset, const uint32_t generation) {
  uint8_t buf[progress_record::kSizeGeneration];
  const size_t n = progress_record::encode(false, /*hasGeneration=*/true, spine, page, pages, 0, charOffset,
                                           generation, buf, sizeof(buf));
  assert(n == progress_record::kSizeGeneration);
  return std::string(reinterpret_cast<const char*>(buf), n);
}

static ProgressRecord decodeDisk(const std::string& path) {
  ProgressRecord rec;
  const auto it = Storage.files.find(path);
  assert(it != Storage.files.end());
  const std::string& bytes = it->second;
  const size_t n = progress_record::decode(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), rec);
  assert(n > 0);
  return rec;
}

static void resetAll() {
  Storage.files.clear();
  Storage.failWriteCount = 0;
  Storage.failReadCount = 0;
  Storage.failReplaceCount = 0;
  Storage.failRenameCount = 0;
  Storage.failReplacePath.clear();
  Storage.openWriteCalls = 0;
  Storage.replaceFileCalls = 0;
  testClockMs = 0;
}

static bool openAt(const char* cacheDir, uint16_t& spine, uint16_t& page, uint16_t& count, uint32_t& offset) {
  return progressManager.openBook(cacheDir, spine, page, count, offset);
}

static void testNewBookSavesFallback() {
  resetAll();
  uint16_t s = 0, p = 0, c = 0;
  uint32_t o = 0;
  assert(!openAt(kBookDir.c_str(), s, p, c, o));
  progressManager.armFallbackPosition(2);
  progressManager.save(2, 0, 10, false, 0);
  assert(progressManager.flushNow());
  const ProgressRecord rec = decodeDisk(kProgressPath);
  assert(rec.spineIndex == 2 && rec.pageNumber == 0 && rec.pageCount == 10);
  progressManager.closeBook();
}

static void testAcceptedSizesRestoreAndOpeningPageSaves() {
  const std::string shapes[] = {
      recordBytes(false, 3, 7, 10),
      recordBytes(true, 3, 7, 10, 100),
      recordGen(3, 7, 10, 100, 7),
  };
  for (const std::string& shape : shapes) {
    resetAll();
    Storage.files[kProgressPath] = shape;
    uint16_t s = 0, p = 0, c = 0;
    uint32_t o = 0;
    assert(openAt(kBookDir.c_str(), s, p, c, o));
    assert(s == 3 && p == 7 && c == 10);
    // Paging back to the opening page after a restored record still saves.
    progressManager.save(2, 0, 10, false, 0);
    assert(progressManager.flushNow());
    const ProgressRecord rec = decodeDisk(kProgressPath);
    assert(rec.spineIndex == 2 && rec.pageNumber == 0 && rec.pageCount == 10);
    progressManager.closeBook();
  }
}

static void testUnreadableRecordKeptUntilMove() {
  const std::string deep = recordBytes(true, 3, 7, 10, 100);
  {
    // Card error on open keeps the saved position, and the next open finds it.
    resetAll();
    Storage.files[kProgressPath] = deep;
    Storage.failReadCount = 1;
    uint16_t s = 0, p = 0, c = 0;
    uint32_t o = 0;
    assert(!openAt(kBookDir.c_str(), s, p, c, o));
    progressManager.armFallbackPosition(2);
    // The fallback page saves are suppressed even while the chapter grows.
    progressManager.save(2, 0, 12, false, 0);
    assert(progressManager.flushNow());
    assert(Storage.files.at(kProgressPath) == deep);
    // A sync started here reports success without overwriting the record.
    assert(progressManager.saveNow(kBookDir.c_str(), 2, 0, 12, false, 0));
    assert(Storage.files.at(kProgressPath) == deep);
    assert(openAt(kBookDir.c_str(), s, p, c, o));
    assert(s == 3 && p == 7);
    progressManager.closeBook();
  }
  {
    // Any move saves again, including going back to the opening page.
    resetAll();
    Storage.files[kProgressPath] = deep;
    Storage.failReadCount = 1;
    uint16_t s = 0, p = 0, c = 0;
    uint32_t o = 0;
    assert(!openAt(kBookDir.c_str(), s, p, c, o));
    progressManager.armFallbackPosition(2);
    progressManager.save(2, 1, 10, false, 0);
    assert(progressManager.flushNow());
    assert(decodeDisk(kProgressPath).pageNumber == 1);
    progressManager.save(2, 0, 10, false, 0);
    assert(progressManager.flushNow());
    const ProgressRecord rec = decodeDisk(kProgressPath);
    assert(rec.spineIndex == 2 && rec.pageNumber == 0);
    progressManager.closeBook();
  }
  {
    // Moving to another spine's page 0 saves (only the fallback spine is kept).
    resetAll();
    Storage.files[kProgressPath] = deep;
    Storage.failReadCount = 1;
    uint16_t s = 0, p = 0, c = 0;
    uint32_t o = 0;
    assert(!openAt(kBookDir.c_str(), s, p, c, o));
    progressManager.armFallbackPosition(2);
    progressManager.save(3, 0, 10, false, 0);
    assert(progressManager.flushNow());
    const ProgressRecord rec = decodeDisk(kProgressPath);
    assert(rec.spineIndex == 3 && rec.pageNumber == 0);
    progressManager.closeBook();
  }
  {
    // End-of-book terminal record saves past the fallback.
    resetAll();
    Storage.files[kProgressPath] = deep;
    Storage.failReadCount = 1;
    uint16_t s = 0, p = 0, c = 0;
    uint32_t o = 0;
    assert(!openAt(kBookDir.c_str(), s, p, c, o));
    progressManager.armFallbackPosition(2);
    assert(progressManager.saveNow(kBookDir.c_str(), 5, 0, 0, false, 0));
    const ProgressRecord rec = decodeDisk(kProgressPath);
    assert(rec.spineIndex == 5 && rec.pageNumber == 0);
    progressManager.closeBook();
  }
  {
    // A failed move write does not count as knowing the position: the
    // fallback latch stays armed and still preserves the old record.
    resetAll();
    Storage.files[kProgressPath] = deep;
    Storage.failReadCount = 1;
    uint16_t s = 0, p = 0, c = 0;
    uint32_t o = 0;
    assert(!openAt(kBookDir.c_str(), s, p, c, o));
    progressManager.armFallbackPosition(2);
    progressManager.save(2, 1, 10, false, 0);
    Storage.failWriteCount = ProgressManager::kMaxFlushAttempts;
    assert(!progressManager.flushNow());
    assert(Storage.files.at(kProgressPath) == deep);
    progressManager.save(2, 0, 10, false, 0);
    assert(progressManager.flushNow());
    assert(Storage.files.at(kProgressPath) == deep);
    progressManager.save(2, 1, 10, false, 0);
    assert(progressManager.flushNow());
    assert(decodeDisk(kProgressPath).spineIndex == 2 && decodeDisk(kProgressPath).pageNumber == 1);
    progressManager.closeBook();
  }
  {
    // Deleting the cache removes the file, so the position is saved again.
    resetAll();
    Storage.files[kProgressPath] = deep;
    Storage.failReadCount = 1;
    uint16_t s = 0, p = 0, c = 0;
    uint32_t o = 0;
    assert(!openAt(kBookDir.c_str(), s, p, c, o));
    progressManager.armFallbackPosition(2);
    Storage.files.erase(kProgressPath);
    progressManager.save(2, 0, 10, false, 0);
    assert(progressManager.flushNow());
    const ProgressRecord rec = decodeDisk(kProgressPath);
    assert(rec.spineIndex == 2 && rec.pageNumber == 0);
    progressManager.closeBook();
  }
  {
    // A wrong-size file is kept on open and replaced after a move.
    resetAll();
    Storage.files[kProgressPath] = "x";
    uint16_t s = 0, p = 0, c = 0;
    uint32_t o = 0;
    assert(!openAt(kBookDir.c_str(), s, p, c, o));
    progressManager.armFallbackPosition(0);
    progressManager.save(0, 0, 10, false, 0);
    assert(progressManager.flushNow());
    assert(Storage.files.at(kProgressPath) == "x");
    progressManager.save(0, 2, 10, false, 0);
    assert(progressManager.flushNow());
    const ProgressRecord rec = decodeDisk(kProgressPath);
    assert(rec.spineIndex == 0 && rec.pageNumber == 2);
    progressManager.closeBook();
  }
}

int main() {
  resetAll();
  progressManager.begin();
  testNewBookSavesFallback();
  testAcceptedSizesRestoreAndOpeningPageSaves();
  testUnreadableRecordKeptUntilMove();
  return 0;
}
"""

with tempfile.TemporaryDirectory(prefix="epub-saved-page-") as directory:
    path = Path(directory)
    (path / "test.cpp").write_text(harness)
    subprocess.run(
        [
            "c++",
            "-std=c++20",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wno-format",
            f"-I{ROOT / 'test/progress_manager/stubs'}",
            f"-I{ROOT}",
            f"-I{ROOT / 'src'}",
            f"-I{ROOT / 'lib'}",
            f"-I{ROOT / 'lib/Memory'}",
            f"-I{ROOT / 'lib/ImageOps/include'}",
            f"-I{ROOT / 'lib/Fnv1a'}",
            str(path / "test.cpp"),
            str(ROOT / "test/progress_manager/stubs/Stubs.cpp"),
            str(ROOT / "src/ProgressManager.cpp"),
            "-o",
            str(path / "test"),
        ],
        check=True,
    )
    subprocess.run([str(path / "test")], check=True)
print("EPUB saved page tests passed")
