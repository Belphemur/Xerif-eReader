// Host tests for ProgressManager's save coordination (PRRT...J3r/J3z):
// a synchronous bypass save (KOReader sync / cache-clear backup / footnote
// origin) with a record that differs from the live mirror must reach disk
// AND be adopted as the live mirror, so a later worker or closeBook() flush
// cannot revert the just-written file.
#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

#include "ProgressManager.h"
#include "activities/reader/ProgressRecord.h"
#include "lib/Epub/CachePath.h"

// Test-controllable wall clock (defined in stubs/Stubs.cpp).
extern unsigned long testClockMs;

namespace {

// Seeds a legacy 10-byte record (offset shape) into the fake file map.
void seedLegacyRecord(const char* path, const uint16_t spine, const uint16_t page, const uint16_t count,
                      const uint32_t offset) {
  uint8_t buf[progress_record::kSizeOffset];
  const size_t n = progress_record::encode(/*hasOffset=*/true, /*hasGeneration=*/false, spine, page, count, offset, 0,
                                           0, buf, sizeof(buf));
  Storage.files[path] = std::string(reinterpret_cast<const char*>(buf), n);
}

ProgressRecord decodeDiskRecord(const std::string& bytes) {
  ProgressRecord rec;
  (void)progress_record::decode(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), rec);
  return rec;
}

std::string encodedRecord(const bool hasOffset, const bool hasGeneration, const uint16_t spine, const uint16_t page,
                          const uint16_t count, const uint32_t offset, const uint32_t charOffset,
                          const uint32_t generation) {
  uint8_t buf[progress_record::kSizeGeneration];
  const size_t n = progress_record::encode(hasOffset, hasGeneration, spine, page, count, offset, charOffset, generation,
                                           buf, sizeof(buf));
  return std::string(reinterpret_cast<const char*>(buf), n);
}

// The migration probe derives the old directory from the book path; tests use
// the same helper so a drifted legacy scheme fails here before device testing.
const std::string kBookPath = "/books/a.epub";
const std::string kCacheDir = "/cache";
const std::string kLegacyDir = makeLegacyEpubCachePath(kBookPath, kCacheDir);
const std::string kNewDir = "/cache/epub_newsize_newmtime";

void seedLegacyDir(const std::string& record) {
  Storage.files.clear();
  Storage.mkdir(kLegacyDir.c_str());
  Storage.files[kLegacyDir + "/progress.bin"] = record;
}

}  // namespace

class ProgressManagerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    Storage.files.clear();
    Storage.failWriteCount = 0;
    testClockMs = 0;
    progressManager.begin();
    seedLegacyRecord("/cache/book/progress.bin", 1, 2, 20, 100);
  }
};

TEST_F(ProgressManagerTest, OpenBookRestoresBaseline) {
  uint16_t spine = 0, page = 0, count = 0;
  uint32_t offset = 0;
  ASSERT_TRUE(progressManager.openBook("/cache/book", spine, page, count, offset));
  EXPECT_EQ(spine, 1);
  EXPECT_EQ(page, 2);
  EXPECT_EQ(count, 20);
  EXPECT_EQ(offset, 100u);
}

TEST_F(ProgressManagerTest, SaveNowAdoptsDivergentRecord) {
  uint16_t spine = 0, page = 0, count = 0;
  uint32_t offset = 0;
  ASSERT_TRUE(progressManager.openBook("/cache/book", spine, page, count, offset));

  // The live mirror moves to a newer position; the interval gate holds the
  // write (worker stub never creates a task, so nothing is flushed).
  progressManager.save(4, 10, 20, false, 0);

  // A synchronous bypass save (KOReader sync) writes a DIFFERENT position.
  ASSERT_TRUE(progressManager.saveNow("/cache/book", 2, 5, 20, true, 555));

  // The file carries the bypass record…
  const auto& bytes = Storage.files.at("/cache/book/progress.bin");
  ASSERT_EQ(bytes.size(), progress_record::kSizeOffset);
  const ProgressRecord rec = decodeDiskRecord(bytes);
  EXPECT_EQ(rec.spineIndex, 2);
  EXPECT_EQ(rec.pageNumber, 5);
  EXPECT_EQ(rec.visibleTextOffset, 555u);

  // …and the mirror adopted it: neither a forced flush nor closeBook may
  // overwrite the just-written file with a different snapshot.
  ASSERT_TRUE(progressManager.flushNow());
  EXPECT_EQ(Storage.files.at("/cache/book/progress.bin"), bytes);

  progressManager.closeBook();
  EXPECT_EQ(Storage.files.at("/cache/book/progress.bin"), bytes);
}

TEST_F(ProgressManagerTest, SaveNowForOtherBookDoesNotAdopt) {
  uint16_t spine = 0, page = 0, count = 0;
  uint32_t offset = 0;
  ASSERT_TRUE(progressManager.openBook("/cache/book", spine, page, count, offset));

  // Bypass save for a DIFFERENT book's file: written to disk, but the open
  // book's in-memory state must stay untouched.
  ASSERT_TRUE(progressManager.saveNow("/cache/other", 9, 1, 30, true, 77));

  const auto& otherBytes = Storage.files.at("/cache/other/progress.bin");
  ASSERT_EQ(otherBytes.size(), progress_record::kSizeOffset);
  const ProgressRecord other = decodeDiskRecord(otherBytes);
  EXPECT_EQ(other.spineIndex, 9);
  EXPECT_EQ(other.pageNumber, 1);
  EXPECT_EQ(other.visibleTextOffset, 77u);

  // The open book's owed position still flushes normally afterwards.
  progressManager.save(4, 10, 20, false, 0);
  ASSERT_TRUE(progressManager.flushNow());
  const ProgressRecord book = decodeDiskRecord(Storage.files.at("/cache/book/progress.bin"));
  EXPECT_EQ(book.spineIndex, 4);
  EXPECT_EQ(book.pageNumber, 10);
  EXPECT_FALSE(book.hasOffset);
}

// A single transient write failure is absorbed by the bounded retry loop.
TEST_F(ProgressManagerTest, FlushRetriesTransientWriteFailure) {
  uint16_t spine = 0, page = 0, count = 0;
  uint32_t offset = 0;
  ASSERT_TRUE(progressManager.openBook("/cache/book", spine, page, count, offset));
  progressManager.save(4, 10, 20, false, 0);

  Storage.failWriteCount = 1;
  EXPECT_TRUE(progressManager.flushNow());
  const ProgressRecord rec = decodeDiskRecord(Storage.files.at("/cache/book/progress.bin"));
  EXPECT_EQ(rec.spineIndex, 4);
  EXPECT_EQ(rec.pageNumber, 10);
}

// A persistent write failure must (a) exhaust the retry budget and (b) report
// false — never a success verdict with the record uncommitted.
TEST_F(ProgressManagerTest, FlushFailureReportsFailure) {
  uint16_t spine = 0, page = 0, count = 0;
  uint32_t offset = 0;
  ASSERT_TRUE(progressManager.openBook("/cache/book", spine, page, count, offset));
  progressManager.save(4, 10, 20, false, 0);

  Storage.failWriteCount = ProgressManager::kMaxFlushAttempts;
  EXPECT_FALSE(progressManager.flushNow());
  // The old record is still on disk (writeAtomic never touched it).
  const ProgressRecord before = decodeDiskRecord(Storage.files.at("/cache/book/progress.bin"));
  EXPECT_EQ(before.spineIndex, 1);
  EXPECT_EQ(before.pageNumber, 2);

  // Transient error gone: the retry writes the newest position.
  EXPECT_TRUE(progressManager.flushNow());
  const ProgressRecord after = decodeDiskRecord(Storage.files.at("/cache/book/progress.bin"));
  EXPECT_EQ(after.spineIndex, 4);
  EXPECT_EQ(after.pageNumber, 10);
}

// closeBook() must preserve the owed state when the flush fails, so a later
// flushNow() (enterPowerOff path) can still persist the newest position.
TEST_F(ProgressManagerTest, CloseBookPreservesOwedStateAfterFlushFailure) {
  uint16_t spine = 0, page = 0, count = 0;
  uint32_t offset = 0;
  ASSERT_TRUE(progressManager.openBook("/cache/book", spine, page, count, offset));
  progressManager.save(5, 12, 20, true, 900);

  Storage.failWriteCount = ProgressManager::kMaxFlushAttempts;
  EXPECT_FALSE(progressManager.flushNow());
  progressManager.closeBook();

  // The preserved state flushes once the SD error clears.
  EXPECT_TRUE(progressManager.flushNow());
  const ProgressRecord rec = decodeDiskRecord(Storage.files.at("/cache/book/progress.bin"));
  EXPECT_EQ(rec.spineIndex, 5);
  EXPECT_EQ(rec.pageNumber, 12);
  EXPECT_EQ(rec.visibleTextOffset, 900u);
}

TEST_F(ProgressManagerTest, CloseBookRejectsLateSave) {
  uint16_t spine = 0, page = 0, count = 0;
  uint32_t offset = 0;
  ASSERT_TRUE(progressManager.openBook("/cache/book", spine, page, count, offset));
  progressManager.save(4, 8, 20, true, 700);

  // Exhaust the retry budget so the close-time flush genuinely fails and
  // bookOpen_ stays true while closing_ gates out later saves. A successful
  // close would not distinguish closing_ from bookOpen_ as the rejection
  // cause, because save() changes nothing on disk by itself.
  Storage.failWriteCount = ProgressManager::kMaxFlushAttempts;
  progressManager.closeBook();
  progressManager.save(9, 9, 20, true, 999);

  // The distinguishing assertion lands only after the flush: clear the
  // simulated error, flush, and require the PRE-CLOSE record on disk, not
  // the late save values.
  Storage.failWriteCount = 0;
  ASSERT_TRUE(progressManager.flushNow());
  const ProgressRecord rec = decodeDiskRecord(Storage.files.at("/cache/book/progress.bin"));
  EXPECT_EQ(rec.spineIndex, 4u);
  EXPECT_EQ(rec.pageNumber, 8u);
  EXPECT_EQ(rec.visibleTextOffset, 700u);

  // Re-open: the disk baseline is the pre-close flush, not the late save.
  spine = 0;
  page = 0;
  count = 0;
  offset = 0;
  ASSERT_TRUE(progressManager.openBook("/cache/book", spine, page, count, offset));
  EXPECT_EQ(spine, 4u);
  EXPECT_EQ(page, 8u);
  EXPECT_EQ(offset, 700u);
}

TEST_F(ProgressManagerTest, FlushWritesMirrorAfterIntervalGate) {
  uint16_t spine = 0, page = 0, count = 0;
  uint32_t offset = 0;
  ASSERT_TRUE(progressManager.openBook("/cache/book", spine, page, count, offset));

  // Position change inside the interval gate: queued-but-not-due (the worker
  // stub never wakes), so nothing reaches disk yet.
  progressManager.save(3, 7, 20, true, 42);

  // Forced flush (sleep / power-off path): the mirror's position lands.
  ASSERT_TRUE(progressManager.flushNow());
  const ProgressRecord rec = decodeDiskRecord(Storage.files.at("/cache/book/progress.bin"));
  EXPECT_EQ(rec.spineIndex, 3);
  EXPECT_EQ(rec.pageNumber, 7);
  EXPECT_EQ(rec.visibleTextOffset, 42u);

  // Baseline advanced: a second forced flush is a no-op.
  const auto bytes = Storage.files.at("/cache/book/progress.bin");
  ASSERT_TRUE(progressManager.flushNow());
  EXPECT_EQ(Storage.files.at("/cache/book/progress.bin"), bytes);
}

// Pins the stub's FAT O_EXCL replaceFile contract that the atomic-publish
// code (ProgressFile::writeAtomic) leans on.
TEST_F(ProgressManagerTest, ReplaceFileFatOExclSemantics) {
  Storage.files["/a/record.bin"] = "old";
  Storage.files["/a/record.bin.tmp"] = "new";

  // Bare rename onto an existing destination must fail, like SdFat on device.
  EXPECT_FALSE(Storage.rename("/a/record.bin.tmp", "/a/record.bin"));
  EXPECT_EQ(Storage.files.at("/a/record.bin"), "old");
  EXPECT_EQ(Storage.files.at("/a/record.bin.tmp"), "new");

  // Publish (remove + rename) succeeds and consumes the temp.
  EXPECT_TRUE(Storage.replaceFile("/a/record.bin.tmp", "/a/record.bin"));
  EXPECT_EQ(Storage.files.at("/a/record.bin"), "new");
  EXPECT_EQ(Storage.files.count("/a/record.bin.tmp"), 0u);

  // Missing temp: the helper refuses without touching the destination.
  EXPECT_FALSE(Storage.replaceFile("/a/missing.tmp", "/a/record.bin"));
  EXPECT_EQ(Storage.files.at("/a/record.bin"), "new");

  // Injected rename failure after the destination was removed: the device
  // contract leaves neither file; the temp stays for the caller to clean up.
  Storage.files["/a/record.bin.tmp"] = "again";
  Storage.files["/a/record.bin"] = "restored";
  Storage.failReplaceCount = 1;
  EXPECT_FALSE(Storage.replaceFile("/a/record.bin.tmp", "/a/record.bin"));
  EXPECT_EQ(Storage.files.count("/a/record.bin"), 0u);
  EXPECT_EQ(Storage.files.count("/a/record.bin.tmp"), 1u);
}

// ── Cache-key migration (design 2026-12-11 D1 + 2026-12-12 rename) ─────────

// Migration runs before the reader opens progress, so it may be the first
// manager user in a fresh process: begin() must not depend on another suite.
class ProgressMigrationTest : public ::testing::Test {
 protected:
  void SetUp() override {
    Storage.files.clear();
    Storage.failWriteCount = 0;
    Storage.failReplaceCount = 0;
    Storage.failRenameCount = 0;
    Storage.failReplacePath.clear();
    testClockMs = 0;
    progressManager.begin();
  }
};

TEST_F(ProgressMigrationTest, RenamePathMovesWholeTreeAndConsumesLegacyDir) {
  const std::string legacyRecord = encodedRecord(/*hasOffset=*/true, /*hasGeneration=*/false, 3, 7, 40, 1234, 0, 0);
  seedLegacyDir(legacyRecord);
  Storage.mkdir((kLegacyDir + "/sections").c_str());
  Storage.files[kLegacyDir + "/sections/0.bin"] = "section-cache";
  Storage.files[kLegacyDir + "/stats.bin"] = "stats-data";
  Storage.files[kLegacyDir + "/progress.bin.tmp"] = "stale staging file";
  int copyCallbackCalls = 0;
  const auto onProgress = [](void* ctx, size_t, size_t) { ++*static_cast<int*>(ctx); };

  ASSERT_TRUE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str(), onProgress,
                                                     &copyCallbackCalls));

  // ADR §3/§9: the legacy dir IS the new dir after a successful rename; no
  // copy callback runs on this path.
  EXPECT_EQ(copyCallbackCalls, 0);
  EXPECT_FALSE(Storage.exists(kLegacyDir.c_str()));
  EXPECT_FALSE(Storage.exists((kLegacyDir + "/progress.bin").c_str()));
  EXPECT_FALSE(Storage.exists((kLegacyDir + "/sections/0.bin").c_str()));
  EXPECT_EQ(Storage.files.at(kNewDir + "/progress.bin"), legacyRecord);
  EXPECT_EQ(Storage.files.at(kNewDir + "/sections/0.bin"), "section-cache");
  EXPECT_EQ(Storage.files.at(kNewDir + "/stats.bin"), "stats-data");
  EXPECT_EQ(Storage.files.count(kNewDir + "/progress.bin.tmp"), 0u);
  EXPECT_EQ(Storage.files.count(kNewDir + "/progress.bin.tmp.tmp"), 0u);

  uint16_t spine = 0, page = 0, count = 0;
  uint32_t offset = 0;
  ASSERT_TRUE(progressManager.openBook(kNewDir.c_str(), spine, page, count, offset));
  EXPECT_EQ(spine, 3u);
  EXPECT_EQ(page, 7u);
  EXPECT_EQ(count, 40u);
  EXPECT_EQ(offset, 1234u);

  // The new record is the migration marker; a second open never re-migrates.
  EXPECT_FALSE(progressManager.willMigrateLegacyCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));
  EXPECT_FALSE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));
}

TEST_F(ProgressMigrationTest, RenamePathVerifiesMovedRecordWithoutRewritingIt) {
  const std::string legacyRecord = encodedRecord(true, false, 3, 7, 40, 1234, 0, 0);
  seedLegacyDir(legacyRecord);
  Storage.openWriteCalls = 0;
  Storage.replaceFileCalls = 0;

  ASSERT_TRUE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));

  // The moved progress.bin is the record itself: no temp write, no replace.
  EXPECT_EQ(Storage.openWriteCalls, 0);
  EXPECT_EQ(Storage.replaceFileCalls, 0);
  EXPECT_EQ(Storage.files.at(kNewDir + "/progress.bin"), legacyRecord);
  EXPECT_EQ(Storage.files.count(kNewDir + "/progress.bin.tmp"), 0u);

  // Restore reads the original bytes back from disk, still without writing.
  uint16_t spine = 0, page = 0, count = 0;
  uint32_t offset = 0;
  ASSERT_TRUE(progressManager.openBook(kNewDir.c_str(), spine, page, count, offset));
  EXPECT_EQ(spine, 3u);
  EXPECT_EQ(page, 7u);
  EXPECT_EQ(count, 40u);
  EXPECT_EQ(offset, 1234u);
  EXPECT_EQ(Storage.openWriteCalls, 0);
  EXPECT_EQ(Storage.replaceFileCalls, 0);
}

TEST_F(ProgressMigrationTest, SixteenByteGenerationShapeSurvivesVerbatim) {
  const std::string legacyRecord = encodedRecord(/*hasOffset=*/false, /*hasGeneration=*/true, 2, 9, 30, 0, 4321, 77);
  seedLegacyDir(legacyRecord);

  ASSERT_TRUE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));
  const auto& bytes = Storage.files.at(kNewDir + "/progress.bin");
  ASSERT_EQ(bytes.size(), progress_record::kSizeGeneration);
  EXPECT_EQ(bytes, legacyRecord);
  EXPECT_FALSE(Storage.exists(kLegacyDir.c_str()));
  const ProgressRecord rec = decodeDiskRecord(bytes);
  EXPECT_TRUE(rec.hasGeneration);
  EXPECT_EQ(rec.charOffset, 4321u);
  EXPECT_EQ(rec.generation, 77u);
  // The base triple still restores through the normal open even when the
  // generation anchor is consumed by the TTF funnel.
  uint16_t spine = 0, page = 0, count = 0;
  uint32_t offset = 0;
  ASSERT_TRUE(progressManager.openBook(kNewDir.c_str(), spine, page, count, offset));
  EXPECT_EQ(spine, 2u);
  EXPECT_EQ(page, 9u);
  EXPECT_FALSE(rec.hasOffset);  // charOffset must never be treated as a text offset
}

TEST_F(ProgressMigrationTest, ProbeIsSideEffectFreeAndRefusesIneligibleLegacy) {
  const std::string legacyRecord = encodedRecord(false, false, 3, 4, 20, 0, 0, 0);
  seedLegacyDir(legacyRecord);

  ASSERT_TRUE(progressManager.willMigrateLegacyCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));
  EXPECT_FALSE(Storage.exists(kNewDir.c_str()));
  EXPECT_EQ(Storage.files.count(kNewDir + "/progress.bin"), 0u);
  EXPECT_EQ(Storage.files.at(kLegacyDir + "/progress.bin"), legacyRecord);
  EXPECT_FALSE(progressManager.willMigrateLegacyCache(nullptr, kCacheDir.c_str(), kNewDir.c_str()));
  EXPECT_FALSE(progressManager.willMigrateLegacyCache(kBookPath.c_str(), nullptr, kNewDir.c_str()));
  EXPECT_FALSE(progressManager.willMigrateLegacyCache(kBookPath.c_str(), kCacheDir.c_str(), nullptr));
  EXPECT_FALSE(progressManager.willMigrateLegacyCache(kBookPath.c_str(), kCacheDir.c_str(), kLegacyDir.c_str()));

  // Legacy dir with no readable progress.bin: probe false, no migration work.
  Storage.files.clear();
  Storage.mkdir(kLegacyDir.c_str());
  EXPECT_FALSE(progressManager.willMigrateLegacyCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));
  EXPECT_FALSE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));
  EXPECT_FALSE(Storage.exists(kNewDir.c_str()));
  EXPECT_TRUE(Storage.exists(kLegacyDir.c_str()));
}

TEST_F(ProgressMigrationTest, RenameFailureFallsBackToCopyAndPreservesLegacy) {
  const std::string legacyRecord = encodedRecord(false, false, 5, 11, 20, 0, 0, 0);
  seedLegacyDir(legacyRecord);
  Storage.mkdir((kLegacyDir + "/sections").c_str());
  Storage.files[kLegacyDir + "/sections/0.bin"] = "section-cache";
  Storage.files[kLegacyDir + "/stats.bin"] = "stats-data";
  Storage.failRenameCount = 1;

  std::vector<std::pair<size_t, size_t>> progress;
  const auto onProgress = [](void* ctx, const size_t done, const size_t total) {
    static_cast<std::vector<std::pair<size_t, size_t>>*>(ctx)->emplace_back(done, total);
  };
  ASSERT_TRUE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str(), onProgress,
                                                     &progress));

  // Rename lost the race: the copy fallback ran and killed nothing.
  EXPECT_TRUE(Storage.exists(kLegacyDir.c_str()));
  EXPECT_EQ(Storage.files.at(kLegacyDir + "/progress.bin"), legacyRecord);
  EXPECT_EQ(Storage.files.at(kLegacyDir + "/sections/0.bin"), "section-cache");
  EXPECT_EQ(Storage.files.at(kNewDir + "/progress.bin"), legacyRecord);
  EXPECT_EQ(Storage.files.at(kNewDir + "/sections/0.bin"), "section-cache");
  EXPECT_EQ(Storage.files.at(kNewDir + "/stats.bin"), "stats-data");

  const size_t expectedTotal = std::string("section-cache").size() + std::string("stats-data").size();
  ASSERT_FALSE(progress.empty());
  EXPECT_EQ(progress.back().first, expectedTotal);
  EXPECT_EQ(progress.back().second, expectedTotal);
}

TEST_F(ProgressMigrationTest, ThumbnailOnlyDestinationTakesRenamePath) {
  const std::string legacyRecord = encodedRecord(true, false, 3, 7, 40, 1234, 0, 0);
  seedLegacyDir(legacyRecord);
  Storage.mkdir((kLegacyDir + "/sections").c_str());
  Storage.files[kLegacyDir + "/sections/0.bin"] = "section-cache";
  // Home generated a thumbnail into the new-key dir before the reader opened.
  Storage.mkdir(kNewDir.c_str());
  Storage.files[kNewDir + "/thumb_120.bmp"] = "thumb";
  Storage.files[kNewDir + "/cover_cf_120.pxc"] = "cover";
  Storage.files[kNewDir + "/.cc1.thumb.tmp"] = "stale-temp";

  ASSERT_TRUE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));

  // The thumbnail-only destination was discarded; the legacy tree moved whole.
  EXPECT_FALSE(Storage.exists(kLegacyDir.c_str()));
  EXPECT_EQ(Storage.files.count(kNewDir + "/thumb_120.bmp"), 0u);
  EXPECT_EQ(Storage.files.count(kNewDir + "/cover_cf_120.pxc"), 0u);
  EXPECT_EQ(Storage.files.count(kNewDir + "/.cc1.thumb.tmp"), 0u);
  EXPECT_EQ(Storage.files.at(kNewDir + "/progress.bin"), legacyRecord);
  EXPECT_EQ(Storage.files.at(kNewDir + "/sections/0.bin"), "section-cache");
}

TEST_F(ProgressMigrationTest, DestinationWithRealStateStillUsesCopyFallback) {
  const std::string legacyRecord = encodedRecord(false, false, 1, 2, 20, 0, 0, 0);
  seedLegacyDir(legacyRecord);
  Storage.mkdir(kNewDir.c_str());
  Storage.files[kNewDir + "/thumb_120.bmp"] = "thumb";
  Storage.files[kNewDir + "/book.bin"] = "newer-local-cache";

  ASSERT_TRUE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));
  EXPECT_TRUE(Storage.exists(kLegacyDir.c_str()));
  EXPECT_EQ(Storage.files.at(kNewDir + "/book.bin"), "newer-local-cache");
  EXPECT_EQ(Storage.files.count(kNewDir + "/thumb_120.bmp"), 1u);
  EXPECT_EQ(Storage.files.at(kNewDir + "/progress.bin"), legacyRecord);
}

TEST_F(ProgressMigrationTest, ConflictCopyFallbackKeepsBothTrees) {
  const std::string legacyRecord = encodedRecord(false, false, 1, 2, 20, 0, 0, 0);
  seedLegacyDir(legacyRecord);
  Storage.mkdir((kLegacyDir + "/sections").c_str());
  Storage.files[kLegacyDir + "/sections/1.bin"] = "from-legacy";
  Storage.files[kLegacyDir + "/book.bin"] = "older-legacy-cache";
  Storage.mkdir(kNewDir.c_str());
  Storage.files[kNewDir + "/book.bin"] = "newer-local-cache";

  ASSERT_TRUE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));
  // BOTH trees exist after the copy fallback; existing new-key files win.
  EXPECT_TRUE(Storage.exists(kLegacyDir.c_str()));
  EXPECT_EQ(Storage.files.at(kLegacyDir + "/progress.bin"), legacyRecord);
  EXPECT_EQ(Storage.files.at(kLegacyDir + "/sections/1.bin"), "from-legacy");
  EXPECT_EQ(Storage.files.at(kNewDir + "/book.bin"), "newer-local-cache");
  EXPECT_EQ(Storage.files.at(kNewDir + "/sections/1.bin"), "from-legacy");
  EXPECT_EQ(Storage.files.at(kNewDir + "/progress.bin"), legacyRecord);
}

TEST_F(ProgressMigrationTest, CopyProgressIsMonotonicAndCompletes) {
  const std::string legacyRecord = encodedRecord(false, false, 2, 4, 20, 0, 0, 0);
  seedLegacyDir(legacyRecord);
  Storage.mkdir((kLegacyDir + "/sections").c_str());
  const std::string bigFile(2500, 'a');
  const std::string nestedFile(3000, 'b');
  Storage.files[kLegacyDir + "/big.bin"] = bigFile;
  Storage.files[kLegacyDir + "/sections/nested.bin"] = nestedFile;
  Storage.mkdir(kNewDir.c_str());  // conflict forces the copy path

  std::vector<std::pair<size_t, size_t>> progress;
  const auto onProgress = [](void* ctx, const size_t done, const size_t total) {
    static_cast<std::vector<std::pair<size_t, size_t>>*>(ctx)->emplace_back(done, total);
  };
  ASSERT_TRUE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str(), onProgress,
                                                     &progress));

  const size_t expectedTotal = bigFile.size() + nestedFile.size();
  ASSERT_GT(progress.size(), 2u);  // initial + chunk updates + final
  size_t previous = 0;
  for (const auto& [done, total] : progress) {
    EXPECT_EQ(total, expectedTotal);
    EXPECT_GE(done, previous);
    EXPECT_LE(done, total);
    previous = done;
  }
  EXPECT_EQ(progress.front().first, 0u);
  EXPECT_EQ(progress.back().first, expectedTotal);
  EXPECT_EQ(progress.back().second, expectedTotal);
  EXPECT_EQ(Storage.files.at(kNewDir + "/big.bin"), bigFile);
  EXPECT_EQ(Storage.files.at(kNewDir + "/sections/nested.bin"), nestedFile);
}

TEST_F(ProgressMigrationTest, ZeroByteConflictMergeReportsSuccess) {
  const std::string legacyRecord = encodedRecord(false, false, 2, 4, 20, 0, 0, 0);
  seedLegacyDir(legacyRecord);
  Storage.mkdir(kNewDir.c_str());
  Storage.files[kNewDir + "/book.bin"] = "newer-local-cache";

  std::vector<std::pair<size_t, size_t>> progress;
  const auto onProgress = [](void* ctx, const size_t done, const size_t total) {
    static_cast<std::vector<std::pair<size_t, size_t>>*>(ctx)->emplace_back(done, total);
  };
  ASSERT_TRUE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str(), onProgress,
                                                     &progress));

  // Nothing to copy: both callbacks are (0,0), and the record is still
  // published so the popup can close at a verified 100%.
  ASSERT_FALSE(progress.empty());
  for (const auto& [done, total] : progress) {
    EXPECT_EQ(done, 0u);
    EXPECT_EQ(total, 0u);
  }
  EXPECT_EQ(Storage.files.at(kNewDir + "/progress.bin"), legacyRecord);
}

TEST_F(ProgressMigrationTest, FailedPublicationAfterLastChunkReportsFailure) {
  const std::string legacyRecord = encodedRecord(false, false, 2, 4, 20, 0, 0, 0);
  seedLegacyDir(legacyRecord);
  Storage.mkdir((kLegacyDir + "/sections").c_str());
  Storage.files[kLegacyDir + "/sections/0.bin"] = "section-cache";
  Storage.mkdir(kNewDir.c_str());  // conflict forces the copy path
  Storage.failReplacePath = kNewDir + "/progress.bin";

  std::vector<std::pair<size_t, size_t>> progress;
  const auto onProgress = [](void* ctx, const size_t done, const size_t total) {
    static_cast<std::vector<std::pair<size_t, size_t>>*>(ctx)->emplace_back(done, total);
  };
  EXPECT_FALSE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str(), onProgress,
                                                      &progress));

  // The chunk copy finished (last callback hit the total), then publication
  // failed: no new record, legacy source intact, and the callback never
  // reported completion beyond the real bytes.
  ASSERT_FALSE(progress.empty());
  EXPECT_EQ(progress.back().first, std::string("section-cache").size());
  EXPECT_EQ(progress.back().second, std::string("section-cache").size());
  EXPECT_EQ(Storage.files.count(kNewDir + "/progress.bin"), 0u);
  EXPECT_EQ(Storage.files.at(kNewDir + "/sections/0.bin"), "section-cache");
  EXPECT_EQ(Storage.files.at(kLegacyDir + "/progress.bin"), legacyRecord);
}

TEST_F(ProgressMigrationTest, WriteFailureOnCopyPathLeavesRetryPossible) {
  const std::string legacyRecord = encodedRecord(false, false, 5, 11, 20, 0, 0, 0);
  seedLegacyDir(legacyRecord);
  Storage.mkdir(kNewDir.c_str());  // conflict forces the copy path
  Storage.failWriteCount = 1;

  EXPECT_FALSE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));
  EXPECT_EQ(Storage.files.count(kNewDir + "/progress.bin"), 0u);
  EXPECT_EQ(Storage.files.at(kLegacyDir + "/progress.bin"), legacyRecord);

  Storage.failWriteCount = 0;
  ASSERT_TRUE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));
  uint16_t spine = 0, page = 0, count = 0;
  uint32_t offset = 0;
  ASSERT_TRUE(progressManager.openBook(kNewDir.c_str(), spine, page, count, offset));
  EXPECT_EQ(spine, 5u);
  EXPECT_EQ(page, 11u);
}

TEST_F(ProgressMigrationTest, PublicationFailureStillRestoresTheLegacyPosition) {
  const std::string legacyRecord = encodedRecord(true, false, 6, 13, 40, 4321, 0, 0);
  seedLegacyDir(legacyRecord);
  Storage.mkdir(kNewDir.c_str());  // conflict forces the copy path
  Storage.failWriteCount = 1;

  ASSERT_FALSE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));
  EXPECT_EQ(Storage.files.count(kNewDir + "/progress.bin"), 0u);

  // D1 §3: the cache copy and the record write are optional; a restored
  // position is not. A later save republishes it under the new key.
  uint16_t spine = 0, page = 0, count = 0;
  uint32_t offset = 0;
  ASSERT_TRUE(progressManager.openBook(kNewDir.c_str(), spine, page, count, offset));
  EXPECT_EQ(spine, 6u);
  EXPECT_EQ(page, 13u);
  EXPECT_EQ(count, 40u);
  EXPECT_EQ(offset, 4321u);
  ASSERT_TRUE(progressManager.saveNow(kNewDir.c_str(), spine, page, count, true, offset));
  EXPECT_EQ(Storage.files.at(kNewDir + "/progress.bin"), legacyRecord);
  progressManager.closeBook();

  // The in-memory fallback is single-use and book-scoped.
  uint16_t otherSpine = 0, otherPage = 0, otherCount = 0;
  uint32_t otherOffset = 0;
  EXPECT_FALSE(progressManager.openBook("/cache/epub_other", otherSpine, otherPage, otherCount, otherOffset));
}

TEST_F(ProgressMigrationTest, NonCanonicalRecordLengthsAreRefused) {
  for (const size_t len : {7u, 11u, 15u}) {
    // Truncate a 16-byte generation record so each length really differs.
    const std::string legacyRecord = encodedRecord(false, true, 4, 8, 20, 0, 999, 77).substr(0, len);
    seedLegacyDir(legacyRecord);
    EXPECT_FALSE(progressManager.willMigrateLegacyCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()))
        << "length " << len;
    EXPECT_FALSE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()))
        << "length " << len;
    EXPECT_FALSE(Storage.exists(kNewDir.c_str())) << "length " << len;
    EXPECT_EQ(Storage.files.at(kLegacyDir + "/progress.bin"), legacyRecord) << "length " << len;
    uint16_t spine = 0, page = 0, count = 0;
    uint32_t offset = 0;
    EXPECT_FALSE(progressManager.openBook(kNewDir.c_str(), spine, page, count, offset)) << "length " << len;
  }
}

TEST_F(ProgressMigrationTest, FailedCachePublishDoesNotLeaveAStagedFile) {
  const std::string legacyRecord = encodedRecord(false, false, 7, 3, 20, 0, 0, 0);
  seedLegacyDir(legacyRecord);
  Storage.mkdir((kLegacyDir + "/sections").c_str());
  Storage.files[kLegacyDir + "/sections/0.bin"] = "section-cache";
  Storage.mkdir(kNewDir.c_str());  // conflict forces the copy path
  Storage.failReplaceCount = 1;

  // The optional cache copy loses its race with the SD card, but the position
  // is still published and the partial stage must not consume card space.
  ASSERT_TRUE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));
  EXPECT_EQ(Storage.files.count(kNewDir + "/sections/0.bin"), 0u);
  EXPECT_EQ(Storage.files.count(kNewDir + "/sections/0.bin.tmp"), 0u);
  EXPECT_EQ(Storage.files.at(kNewDir + "/progress.bin"), legacyRecord);
  EXPECT_EQ(Storage.files.at(kLegacyDir + "/progress.bin"), legacyRecord);
}

TEST_F(ProgressMigrationTest, PartialTreeDoesNotOverwriteExistingFiles) {
  const std::string legacyRecord = encodedRecord(false, false, 1, 2, 20, 0, 0, 0);
  seedLegacyDir(legacyRecord);
  Storage.mkdir((kLegacyDir + "/sections").c_str());
  Storage.files[kLegacyDir + "/sections/1.bin"] = "from-legacy";
  Storage.mkdir(kNewDir.c_str());
  Storage.files[kNewDir + "/book.bin"] = "newer-local-cache";
  Storage.files[kLegacyDir + "/book.bin"] = "older-legacy-cache";

  ASSERT_TRUE(progressManager.migrateLegacyEpubCache(kBookPath.c_str(), kCacheDir.c_str(), kNewDir.c_str()));
  EXPECT_EQ(Storage.files.at(kNewDir + "/book.bin"), "newer-local-cache");
  EXPECT_EQ(Storage.files.at(kNewDir + "/sections/1.bin"), "from-legacy");
  EXPECT_EQ(Storage.files.at(kNewDir + "/progress.bin"), legacyRecord);
  EXPECT_EQ(Storage.files.at(kLegacyDir + "/book.bin"), "older-legacy-cache");
}
