# One decryption seam for both reader engines

Status: Draft for owner review — directive: "Consolidation now, already
waiting for the epub from the user" (2026-12-01). The directive settles the
fork: one decryption seam serving both reader engines. This record names the
shape and the owner-vetoable judgment calls.

## TL;DR

Both reader engines read the same EPUB bytes on the SD card. Today only the
legacy engine can read encrypted books, because only the legacy path has a
decryption seam; the TTF (FreeInkBook) engine refuses encrypted books
fail-closed. This design gives both engines one shared decryption seam at
the `BookSource` boundary, keeps key handling on the firmware side, and
keeps the TTF engine's fail-closed manifest scan as the authority on
"is this book content-encrypted".

## Context

Today's shape (verified at origin/develop be6fe5274):

```
EpubReaderActivity::openBook
├── legacy: Epub::load() → openProtection() → openProtectedBook()
│            └── SdByteSource (HalFile) → ProtectedBook decryptor
│                 (only path that can read encrypted entries)
└── TTF:    TtfBookRuntime::open() → SdCardBookSource (HalFile, RAW bytes)
              └── Book::open() → fails closed: BookStatus::Encrypted
                  (FreeInkBook.cpp:41-49) — no decryptor exists to hand it
```

- The decryption machinery lives in `lib/Epub/ContentProtection.cpp`
  (`openProtectedBook()` → `ContentDecryptor` interface, `SdByteSource`,
  ProtectedBook/ZipScan in the ContentProtection SDK lib).
- The TTF engine's data path (`src/adapters/SdCardBookSource.cpp`,
  `ZipEntryReader` streaming raw SD bytes) has no hook where a decryptor
  could sit: `SdCardBookSource::readAt()` serves raw SD bytes; downstream
  `ZipEntryReader::read()` inflates whatever `readAt` returns.
- Issue #351 showed the failure shape this consolidation does not fix but
  must not hide: both engines' zip scans fail on the same files; the
  diagnostics commit (5f0da4553) is the instrumentation for the
  root-cause round (parked pending the reporter's EPUB).

## Decision

**D1 — The seam is `BookSource` (DRY).**
A `DecryptingBookSource` adapter (SDK, next to `BookSource.h`) wraps any
`BookSource&` (raw SD) plus an optional byte-level decrypt callback the
firmware supplies at construction:
`bool decrypt(uint64_t offset, uint32_t len, uint8_t* buf)`.
`readAt` serves plaintext through the callback; `size()` stays the raw
file size — the zip EOCD scan and FIBP cache layouts are source-relative
and must not move.

**D1a — Raw entries keep working.**
`ZipEntryReader`'s headerless raw entries (`rawEntry()`,
`include/epub/ZipCatalog.h:86`, offset 0 = the source itself) keep
working: decryption is a byte-level transform on `readAt` windows;
catalog/FIBP/image offsets are already source-relative and unchanged.

**D1b — Fail-closed stays.**
`Book::open()`'s manifest scan (FreeInkBook.cpp:41-49) stays the
authority: with a decrypt callback provided, it proceeds; without one,
`BookStatus::Encrypted` is unchanged. The SDK stays freestanding C++17,
no heap, callback-based — no wolfSSL in the SDK.

**D2 — Firmware owns keys (SOLID — one writer per concern).**
All key/loan/clock logic (BookKey read, TrustedTime loan enforcement,
`WolfsslCrypto` lifetime) stays in `lib/Epub/ContentProtection.cpp`.
The SDK adapter receives the callback only; key material never crosses
the boundary in a form the SDK can read. The firmware-side
`ContentDecryptor` interface stays the firmware contract; a thin bridge
maps it onto the byte-level callback and is deleted when the legacy
path retires. The bridge is the only place mapping the two interfaces.

**D3 — The legacy path shrinks to a key provider.**
`openProtectedBook()` keeps its job (probe, key, loan checks) but
produces the byte-level callback bound to the key; the reader wires
`DecryptingBookSource(rawSource, callback)` for BOTH engines:
- TTF: `TtfBookRuntime`'s `bookSource_` becomes the decrypting wrapper
  when the book needs it.
- Legacy: `Epub::load()` consumes the same wrapped source instead of
  opening its own `ZipFile(filepath)` handle directly on encrypted books.

**D4 — Rollout in one PR, ordered so every commit builds.**
Ordered commits: (1) SDK adapter + host tests, (2) firmware bridge +
wiring both engines through the adapter. **Owner-vetoable default:**
encrypted-only wiring — non-encrypted books keep the raw source, because
a pass-through adapter on every read adds one indirection to the hot
path for books that need none. (The alternative — wiring ALL books
through the adapter always — simplifies the call sites at hot-path cost.)

**D4-note — what this consolidation does NOT do.** No change to zip/EOCD
scan behavior, no 1 KB window widening, no HalStorage change. The
issue-351 root cause stays parked pending the reporter's EPUB; the seam
sits above the HalFile/SD layer where the suspected bug lives.

## Consequences

- Both engines read encrypted books the same way, from one seam (DRY).
- The SDK stays freestanding: callback-based, no heap, no crypto library;
  keys stay on the firmware side.
- Encrypted-book reads cost one callback invocation per read window —
  per window, not per byte, and only for encrypted books under the D4
  default.
- Non-encrypted books keep the raw source with zero added indirection.
- The legacy `ContentDecryptor` interface survives as the firmware-side
  contract via the bridge; deleted when the legacy path retires.

## Non-goals

- No change to zip/EOCD scanning, the 1 KB scan window, or HalStorage.
- No SDK dependency on wolfSSL or any crypto library.
- Does not fix issue #351's root cause (parked pending the reporter's
  EPUB; diagnostics commit 5f0da4553 ready).
- Does not change cache invalidation: FIBP generation hash is unchanged;
  encryption state is a per-open property, not a cache key.
