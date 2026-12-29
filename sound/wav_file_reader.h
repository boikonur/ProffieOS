#ifndef SOUND_WAV_FILE_READER_H
#define SOUND_WAV_FILE_READER_H

#include "../common/file_reader.h"

// Only the WAV decoder uses these slots. Keep the existing FileReader on
// smaller targets, on older cores and where SerialFlash has priority.
#if defined(ENABLE_SD) && defined(ARDUINO_ARCH_STM32L4) && !defined(ENABLE_SERIALFLASH) && defined(__has_include)
#if __has_include(<DOSFSBufferedReader.h>)
#include <DOSFSBufferedReader.h>

// With the external-buffer API, share the V3 budget among active files.
// Either legacy override still selects fixed-size, dedicated slots.
#if PROFFIEBOARD_VERSION == 3 && defined(DOSFS_BUFFERED_READER_EXTERNAL) && \
    !defined(WAV_READ_AHEAD_BYTES) && !defined(WAV_READ_AHEAD_FILES)
#ifndef WAV_READ_AHEAD_POOL_BYTES
#define WAV_READ_AHEAD_POOL_BYTES 24576
#endif
#ifdef NUM_WAV_PLAYERS
#define WAV_READ_AHEAD_FILES NUM_WAV_PLAYERS
#else
// Standalone decoder builds may not include sound.h.
#define WAV_READ_AHEAD_FILES 7
#endif
// The prefetch loop uses the largest possible share as its upper bound.
#define WAV_READ_AHEAD_BYTES (((WAV_READ_AHEAD_POOL_BYTES / 512 + 1) / 2) * 512)
#if WAV_READ_AHEAD_POOL_BYTES > 0 && WAV_READ_AHEAD_FILES > 0
#define PROFFIE_WAV_SHARED_POOL
#endif
static_assert(WAV_READ_AHEAD_POOL_BYTES % 512 == 0 &&
              (!WAV_READ_AHEAD_POOL_BYTES || WAV_READ_AHEAD_POOL_BYTES / 512 >= WAV_READ_AHEAD_FILES),
              "Use zero or at least one whole sector per WAV player");
#endif

#ifndef WAV_READ_AHEAD_BYTES
#if PROFFIEBOARD_VERSION == 3
#ifdef DOSFS_BUFFERED_READER_PREFETCH
#define WAV_READ_AHEAD_BYTES 16384
#else
// The original buffered reader refills its entire buffer in one operation.
#define WAV_READ_AHEAD_BYTES 2048
#endif
#else
#define WAV_READ_AHEAD_BYTES 0
#endif
#endif
#ifndef WAV_READ_AHEAD_FILES
#define WAV_READ_AHEAD_FILES 2
#endif

#if WAV_READ_AHEAD_BYTES > 0 && WAV_READ_AHEAD_FILES > 0
#define PROFFIE_WAV_READ_AHEAD 1
#endif
#endif
#endif

#ifndef PROFFIE_WAV_READ_AHEAD
#define PROFFIE_WAV_READ_AHEAD 0
#endif

#if PROFFIE_WAV_READ_AHEAD

// Open and close only from normal file service under the same ownership
// rules as FileReader. Cache-only service never changes slot ownership.
class WavFileReader {
  struct Slot {
#ifdef PROFFIE_WAV_SHARED_POOL
    DOSFSExternalReader reader;
#else
    DOSFSBufferedReader<WAV_READ_AHEAD_BYTES> reader;
#endif
#ifdef DOSFS_BUFFERED_READER_IS_OPEN
    bool busy() const { return reader.isOpen(); }
#else
    bool claimed = false;
    bool busy() const { return claimed; }
#endif
  };
  static Slot slots_[WAV_READ_AHEAD_FILES];
#ifdef PROFFIE_WAV_SHARED_POOL
  alignas(4) static uint8_t pool_[WAV_READ_AHEAD_POOL_BYTES];
  enum : uint8_t { pending = 1, reserved = 2, draining = 4, compact = 8 };
  static uint8_t layout_;
  static uint8_t Layout() { return __atomic_load_n(&layout_, __ATOMIC_ACQUIRE); }
#if WAV_READ_AHEAD_POOL_BYTES >= 24576 && !defined(ENABLE_I2S_OUT) && !defined(ENABLE_SPDIF_OUT) && !defined(FILTER_CUTOFF_FREQUENCY)
#define PROFFIE_WAV_WRITE_RESERVE
  friend class AudioWriteReserve;
#ifdef DOSFS_BUFFERED_READER_CACHED_BYTES
#define PROFFIE_WAV_WRITE_COVERAGE
#endif
  static constexpr unsigned reserve_bytes = 16384;
#else
  static constexpr unsigned reserve_bytes = 0;
#endif

  // bind() preserves the logical cursor. Do not change the layout during
  // prefetch, cache-only service or foreground close.
  static void Redistribute(unsigned keep = 0) {
    // The last output interrupt may return the reserve during this pass.
    // In that case pending stays set and the next pass restores full slices.
    uint8_t layout = __atomic_fetch_and(&layout_, uint8_t(~pending), __ATOMIC_ACQ_REL);
    if (layout & reserved) keep = reserve_bytes;
    unsigned active = 0;
    for (auto& slot : slots_) active += slot.busy();
    // Leave room for a second voice without disturbing the first one.
    const unsigned shares = std::max(active, 2u);
    const unsigned sectors = (WAV_READ_AHEAD_POOL_BYTES - keep) / 512;
    const unsigned base = sectors / shares, extra = sectors % shares;
    unsigned index = 0, offset = 0;
    for (auto& slot : slots_) {
      if (!slot.busy()) continue;
      // Either half is valid for a lone survivor. Retaining the second
      // half saves a seek when the first voice stops or changes effects.
      if (!keep && active == 1 && base && slot.reader.capacity() >= base * 512) return;
      const unsigned bytes = (base + (index < extra)) * 512;
      slot.reader.bind(pool_ + offset, bytes);
      offset += bytes;
      ++index;
    }
  }
#endif
  Slot* slot_ = nullptr;
  FileReader plain_;
  bool seek_failed_ = false;

public:
  WavFileReader() = default;
  WavFileReader(const WavFileReader&) = delete;
  WavFileReader& operator=(const WavFileReader&) = delete;
  ~WavFileReader() { ReleaseIdleCache(); }

  bool OpenFast(const char* name) {
    Close();
    if (!LSFS::IsMounted()) return false;
    for (auto& slot : slots_) {
      if (slot.busy()) continue;
      if (!slot.reader.open(name)) return false;
#ifndef DOSFS_BUFFERED_READER_IS_OPEN
      slot.claimed = true;
#endif
      slot_ = &slot;
#ifdef PROFFIE_WAV_SHARED_POOL
      Redistribute();
#endif
      return true;
    }
    return plain_.OpenFast(name);
  }

  bool IsOpen() { return slot_ || plain_.IsOpen(); }

  void ReleaseIdleCache() {
    if (!slot_) return;
    Slot* slot = slot_;
    slot_ = nullptr;
    slot->reader.close();
#ifndef DOSFS_BUFFERED_READER_IS_OPEN
    slot->claimed = false;
#endif
#ifdef PROFFIE_WAV_SHARED_POOL
    __atomic_fetch_or(&layout_, pending, __ATOMIC_RELEASE);
#endif
    seek_failed_ = false;
  }

  void Close() {
    if (slot_) ReleaseIdleCache();
    else plain_.Close();
  }

  bool Failed() const {
    return slot_ && (seek_failed_ || slot_->reader.error());
  }

#ifdef PROFFIE_WAV_SHARED_POOL
  // A close can free space while other voices still have buffered samples.
  // Reclaim it on normal reads or before enabling interrupt cache service.
  static void PrepareCache() {
    if (Layout() & pending) Redistribute();
  }
#endif

  int Read(uint8_t* dst, int n) {
    if (n <= 0) return 0;
    if (!slot_) return plain_.Read(dst, n);
    if (Failed()) return -1;
#ifdef PROFFIE_WAV_SHARED_POOL
    PrepareCache();
#endif
    int got = slot_->reader.read(dst, n);
    return Failed() ? -1 : got;
  }

#ifdef DOSFS_BUFFERED_READER_PREFETCH
#ifdef PROFFIE_WAV_WRITE_COVERAGE
  unsigned CachedBytes(size_t remaining) const {
    if (!slot_ || seek_failed_) return 0;
    const auto& reader = slot_->reader;
    const unsigned cached = reader.cachedBytes();
    if (cached >= remaining) return remaining;
    // A truncated chunk can end mid-sector. ReadCached cannot supply
    // a partial request, so count through the last full boundary only.
    return cached - std::min(cached, unsigned((reader.position() + cached) & 511));
  }
#endif
  bool CanReadCached() const { return slot_ != nullptr; }
  int ReadCached(uint8_t* dst, int n) {
    if (!slot_ || seek_failed_ || n <= 0) return 0;
    return slot_->reader.readCached(dst, n);
  }
  unsigned PrefetchPasses() const {
    if (!slot_) return 0;
#ifdef PROFFIE_WAV_SHARED_POOL
    // A circular slice can split one batch across the wrap boundary.
    return (slot_->reader.capacity() + 2047) / 2048 + 1;
#else
    return (WAV_READ_AHEAD_BYTES + 2047) / 2048;
#endif
  }
  void Prefetch() {
    if (!slot_) return;
#if defined(PROFFIE_WAV_SHARED_POOL) && defined(DOSFS_BUFFERED_READER_MINIMUM)
    // Batch small transfers, leaving at least two thirds of a normal
    // slice available before a top-up. Tiny pools refill every sector.
    const size_t bytes = slot_->reader.capacity();
    // A long mixed reserve can cover refilling two sectors together.
    // Avoid a separate card transaction for each voice on every sector.
#ifdef PROFFIE_WAV_WRITE_COVERAGE
    // In compact mode small windows fit into one read. Wait
    // until empty so the write path need not alternate files as often.
    if ((Layout() & compact) && bytes <= 2048) {
      slot_->reader.prefetch(bytes);
      return;
    }
#endif
    const bool paired = bytes >= 3072 || (Layout() & reserved);
    slot_->reader.prefetch(bytes >= 6144 ? 2048 : paired ? 1024 : 512);
#else
    slot_->reader.prefetch();
#endif
  }
#endif

  uint32_t Tell() { return slot_ ? slot_->reader.position() : plain_.Tell(); }
  uint32_t FileSize() { return slot_ ? slot_->reader.size() : plain_.FileSize(); }

  void Rewind() {
    if (slot_) seek_failed_ = !slot_->reader.seek(0);
    else plain_.Rewind();
  }

  void Skip(uint32_t n) {
    if (!slot_) return plain_.Skip(n);
    const uint32_t pos = Tell();
    if (n > FileSize() - pos || !slot_->reader.seek(pos + n)) seek_failed_ = true;
  }

  int AlignRead(int n) {
    if (!slot_) return plain_.AlignRead(n);
    return std::min(n, 512 - int(Tell() & 511));
  }
};

WavFileReader::Slot WavFileReader::slots_[WAV_READ_AHEAD_FILES];
#ifdef PROFFIE_WAV_SHARED_POOL
alignas(4) uint8_t WavFileReader::pool_[WAV_READ_AHEAD_POOL_BYTES];
uint8_t WavFileReader::layout_ = 0;
#endif

#else

using WavFileReader = FileReader;

#endif
#endif
