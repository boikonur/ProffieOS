#ifndef SOUND_WAV_FILE_READER_H
#define SOUND_WAV_FILE_READER_H

#include "../common/file_reader.h"

// Only the WAV decoder uses these slots. Keep the existing FileReader on
// smaller targets, on older cores and where SerialFlash has priority.
#if defined(ENABLE_SD) && defined(ARDUINO_ARCH_STM32L4) && !defined(ENABLE_SERIALFLASH) && defined(__has_include)
#if __has_include(<DOSFSBufferedReader.h>)
#include <DOSFSBufferedReader.h>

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
    DOSFSBufferedReader<WAV_READ_AHEAD_BYTES> reader;
    bool busy = false;
  };
  static Slot slots_[WAV_READ_AHEAD_FILES];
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
      if (slot.busy) continue;
      slot.busy = true;
      if (!slot.reader.open(name)) {
        slot.busy = false;
        return false;
      }
      slot_ = &slot;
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
    slot->busy = false;
    seek_failed_ = false;
  }

  void Close() {
    if (slot_) ReleaseIdleCache();
    else plain_.Close();
  }

  bool Failed() const {
    return slot_ && (seek_failed_ || slot_->reader.error());
  }

  int Read(uint8_t* dst, int n) {
    if (n <= 0) return 0;
    if (!slot_) return plain_.Read(dst, n);
    if (Failed()) return -1;
    int got = slot_->reader.read(dst, n);
    return Failed() ? -1 : got;
  }

#ifdef DOSFS_BUFFERED_READER_PREFETCH
  bool CanReadCached() const { return slot_ != nullptr; }
  int ReadCached(uint8_t* dst, int n) {
    if (!slot_ || seek_failed_ || n <= 0) return 0;
    return slot_->reader.readCached(dst, n);
  }
  void Prefetch() {
    if (slot_) slot_->reader.prefetch();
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

#else

using WavFileReader = FileReader;

#endif
#endif
