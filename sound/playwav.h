#ifndef SOUND_PLAYWAV_H
#define SOUND_PLAYWAV_H

#include "wav_file_reader.h"
#include "../common/state_machine.h"
#include "audiostream.h"

#if PROFFIE_WAV_READ_AHEAD && defined(DOSFS_BUFFERED_READER_PREFETCH)
#define PROFFIE_WAV_CACHE_SERVICE
#endif

// Simple upsampler code, doubles the number of samples with
// 2-lobe lanczos upsampling.
#define UPSCALE_C1 24757
#define UPSCALE_C2 -8191

#if 1
#define UPSAMPLE_FUNC(NAME, EMIT)                                  \
  void NAME(int16_t sample) {                                      \
    upsample_buf_##NAME##_a_ = upsample_buf_##NAME##_b_;           \
    upsample_buf_##NAME##_b_ = upsample_buf_##NAME##_c_;           \
    upsample_buf_##NAME##_c_ = upsample_buf_##NAME##_d_;           \
    upsample_buf_##NAME##_d_ = sample;                             \
    EMIT(clamptoi16((upsample_buf_##NAME##_a_ * UPSCALE_C2 +       \
          upsample_buf_##NAME##_b_ * UPSCALE_C1 +                  \
          upsample_buf_##NAME##_c_ * UPSCALE_C1 +                  \
                   upsample_buf_##NAME##_d_ * UPSCALE_C2) >> 15)); \
    EMIT(upsample_buf_##NAME##_c_);                                \
  }                                                                \
  void clear_##NAME() {                                            \
    upsample_buf_##NAME##_a_ = 0;                                  \
    upsample_buf_##NAME##_b_ = 0;                                  \
    upsample_buf_##NAME##_c_ = 0;                                  \
    upsample_buf_##NAME##_d_ = 0;                                  \
  }                                                                \
  int16_t upsample_buf_##NAME##_a_ = 0;                            \
  int16_t upsample_buf_##NAME##_b_ = 0;                            \
  int16_t upsample_buf_##NAME##_c_ = 0;                            \
  int16_t upsample_buf_##NAME##_d_ = 0
#else
#define UPSAMPLE_FUNC(NAME, EMIT)                                  \
  void NAME(int16_t sample) {                                      \
      EMIT(sample);      EMIT(sample);                             \
  }                                                                \
  void clear_##NAME() {                                            \
  }
#endif

#define DOWNSAMPLE_FUNC(NAME, EMIT)                                \
  void NAME(int16_t sample) {                                      \
    if (downsample_flag_##NAME##_) {                               \
      EMIT((downsample_buf_##NAME##_ + sample) >> 1);              \
      downsample_flag_##NAME##_ = false;                           \
    } else {                                                       \
      downsample_buf_##NAME##_ = sample;                           \
      downsample_flag_##NAME##_ = true;                            \
    }                                                              \
  }                                                                \
  void clear_##NAME() {                                            \
    downsample_buf_##NAME##_ = 0;                                  \
    downsample_flag_##NAME##_ = false;                             \
  }                                                                \
  int16_t downsample_buf_##NAME##_ = 0;                            \
  bool downsample_flag_##NAME##_ = false

// PlayWav reads a file from serialflash or SD and converts
// it into a stream of samples. Note that because it can
// spend some time reading data between samples, the
// reader must have enough buffers to provide smooth playback.
class PlayWav : StateMachine, public ProffieOSAudioStream {
public:
  PlayWav() : run_(false), effect_(nullptr), sample_bytes_(0) {}
  void Play(StringPiece filename, float start = 0.0) {
    if (!filename) return;
    filename.pasteZ(filename_);
    new_file_id_ = Effect::FileID();
    start_ = start;
    run_.set(true);
  }

  const char* Filename() const {
    return filename_;
  }

  void PlayOnce(const Effect::FileID& file_id, float start = 0.0) {
    sample_bytes_.set(0);
    new_file_id_ = file_id;
    if (new_file_id_) {
      new_file_id_.GetName(filename_);
      start_ = start;
      effect_.set(nullptr);
      run_.set(true);
    }
    PlayLoop(file_id.GetEffect()->GetFollowing());
  }

  void PlayLoop(Effect* effect) {
    effect_.set(effect);
  }

#if 0
  void Stop() override {
    noInterrupts();
    run_.set(false);
    state_machine_.reset_state_machine();
    effect_.set(nullptr);
    written_ = num_samples_ = 0;
    interrupts();
  }
#endif

  // No need to stop interrupts since this is
  // already called from the reader (interrupt) thread.
  void StopFromReader() override {
#ifdef PROFFIE_WAV_CACHE_SERVICE
    decoding_.set(false);
#endif
    run_.set(false);
    state_machine_.reset_state_machine();
    effect_.set(nullptr);
    written_ = num_samples_ = 0;
  }

  bool isPlaying() const {
    return run_.get();
  }

private:
  void Emit1(uint16_t sample) {
    samples_[num_samples_++] = sample;
  }
  UPSAMPLE_FUNC(Emit2, Emit1);
  UPSAMPLE_FUNC(Emit4, Emit2);
  DOWNSAMPLE_FUNC(Emit05, Emit1);

  uint32_t header(int n) const {
    return ((uint32_t *)buffer)[n+2];
  }

  template<int bits> int16_t read2() {
    if (bits == 8) return (*(ptr_++) << 8) - 32768;
    ptr_ += bits / 8 - 2;
    int16_t ret = *(int16_t*)ptr_;
    ptr_ += 2;
    return ret;
  }

  void AbortDecodeBytes(const char* why) {
    default_output->println(why);
    len_ = 0;
    to_read_ = 0;
    ptr_ = end_;
    effect_.set(nullptr);
  }

  template<int bits, int channels, int rate>
  void DecodeBytes4() {
    while (end_ - ptr_ >= channels * bits / 8 &&
           num_samples_ < (int)NELEM(samples_)) {
      int v = 0;
      if (channels == 1) {
        v = read2<bits>();
      } else {
        v = read2<bits>();
        v += read2<bits>();
        v >>= 1;
      }
      if (rate == AUDIO_RATE) {
        Emit1(v);
      } else if (rate == AUDIO_RATE / 2) {
        Emit2(v);
      } else if (rate == AUDIO_RATE / 4) {
        Emit4(v);
      } else if (rate == AUDIO_RATE * 2) {
        Emit05(v);
      } else {
        AbortDecodeBytes("Unsupported rate.");
      }
    }
  }

  template<int bits, int channels>
  void DecodeBytes3() {
    if (rate_ == 44100)
      DecodeBytes4<bits, channels, 44100>();
    else if (rate_ == 22050)
      DecodeBytes4<bits, channels, 22050>();
    else if (rate_ == 11025)
      DecodeBytes4<bits, channels, 11025>();
    else
      AbortDecodeBytes("Unsupported rate.");
  }

  template<int bits>
  void DecodeBytes2() {
    if (channels_ == 1) DecodeBytes3<bits, 1>();
    else if (channels_ == 2) DecodeBytes3<bits, 2>();
    else AbortDecodeBytes("unsupported number of channels");
  }

  void DecodeBytes() {
    if (bits_ == 8) DecodeBytes2<8>();
    else if (bits_ == 16) DecodeBytes2<16>();
//    else if (bits_ == 24) DecodeBytes2<24>();
//    else if (bits_ == 32) DecodeBytes2<32>();
    else AbortDecodeBytes("Unsupported sample size.");
  }

  // RIFF chunk lengths exclude the alignment byte. Accept unpadded data
  // at EOF, and check the whole skip before adding offsets or seeking.
  bool SkipChunk(uint32_t bytes) {
    const uint32_t pos = file_.Tell();
    const uint32_t size = file_.FileSize();
    if (pos > size || bytes > size - pos) return false;
    if (bytes < size - pos) bytes += (pos + bytes) & 1;
    if (bytes) file_.Skip(bytes);
    return file_.Tell() == pos + bytes;
  }

  int ReadFile(int n) {
    SCOPED_PROFILER();
    return file_.Read(buffer + 8, n);
  }

  void loop() {
    STATE_MACHINE_BEGIN();
#ifdef PROFFIE_WAV_CACHE_SERVICE
    // A DMA stop can reset the coroutine between the player checking the
    // cache and entering read(). Never take the open/close path under lock.
    while (cache_only_) YIELD();
#endif
    while (true) {
      while (!run_.get() && !effect_.get()) {
#if PROFFIE_WAV_READ_AHEAD
        // StopFromReader runs in the audio interrupt. Defer file I/O and
        // return its slot here, when the normal decoder is idle.
        file_.ReleaseIdleCache();
#endif
        YIELD();
      }
      if (!run_.get()) {
        new_file_id_ = old_file_id_.GetFollowing(effect_.get());
        if (!new_file_id_) goto fail;
        new_file_id_.GetName(filename_);
        run_.set(true);
        effect_.set(effect_.get()->GetFollowing());
      }
      if (new_file_id_ && new_file_id_ == old_file_id_ && file_.IsOpen()) {
        // Minor optimization: If we're reading the same file
        // as before, then seek to 0 instead of open/close file.
        file_.Rewind();
      } else {
        if (!file_.OpenFast(filename_)) {
          default_output->print("File ");
          default_output->print(filename_);
          default_output->println(" not found.");
          goto fail;
        }
        YIELD();
        old_file_id_ = new_file_id_;
      }
      sample_bytes_.set(0);
      wav_ = endswith(".wav", filename_);
      if (wav_) {
        if (ReadFile(12) != 12) {
          default_output->println("Failed to read 12 bytes.");
          goto fail;
        }
        if (header(0) != 0x46464952 || header(2) != 0x45564157) {
          default_output->println("Not RIFF WAVE.");
          YIELD();
          goto fail;
        }

        // Look for FMT header.
        while (true) {
          if (ReadFile(8) != 8) {
            default_output->println("Failed to read 8 bytes.");
            goto fail;
          }

          len_ = header(1);
          if (header(0) != 0x20746D66) {  // 'fmt '
            if (!SkipChunk(len_)) goto fail;
            continue;
          }
          if (len_ < 16) {
            default_output->println("FMT header is wrong size..");
            goto fail;
          }
          break;
        }

        if (16 != ReadFile(16)) {
          default_output->println("Read failed.");
          goto fail;
        }
        if (len_ > 16 && !SkipChunk(len_ - 16)) goto fail;
        if ((header(0) & 0xffff) != 1) {
          default_output->println("Wrong format.");
          goto fail;
        }
        // Check full-width fields before narrowing or using the frame size.
        const uint32_t channels = header(0) >> 16;
        const uint32_t bits = header(3) >> 16;
        const uint32_t rate = header(1);
        if ((channels != 1 && channels != 2) ||
            (bits != 8 && bits != 16) ||
            (rate != 44100 && rate != 22050 && rate != 11025)) {
          default_output->println("Unsupported PCM format.");
          effect_.set(nullptr);
          goto fail;
        }
        channels_ = channels;
        rate_ = rate;
        bits_ = bits;
      } else {
         channels_ = 1;
         rate_ = 44100;
         bits_ = 16;
      }
      default_output->print("channels: ");
      default_output->print(channels_);
      default_output->print(" rate: ");
      default_output->print(rate_);
      default_output->print(" bits: ");
      default_output->println(bits_);

      ptr_ = buffer + 8;
      end_ = buffer + 8;

      while (true) {
        if (wav_) {
#if PROFFIE_WAV_READ_AHEAD
          if (file_.Failed()) goto fail;
#endif
          if ((file_.Tell() & 1) && !SkipChunk(0)) goto fail;
          if (file_.Tell() == file_.FileSize()) break;
          if (ReadFile(8) != 8) goto fail;
          len_ = header(1);
          if (header(0) != 0x61746164) {
            if (!SkipChunk(len_)) goto fail;
            continue;
          }
        } else {
          if (file_.Tell() >= file_.FileSize()) break;
          len_ = file_.FileSize() - file_.Tell();
        }
        if (!len_) continue;
        // A looping file needs at least one complete frame to make progress.
        if (len_ < channels_ * bits_ / 8) goto fail;
        sample_bytes_.set(len_);

        if (start_ != 0.0) {
          int samples = Fmod(start_, length()) * rate_;
          int bytes_to_skip = samples * channels_ * bits_ / 8;
          file_.Skip(bytes_to_skip);
          len_ -= bytes_to_skip;
          start_ = 0.0;
        }

#ifdef PROFFIE_WAV_CACHE_SERVICE
        decoding_.set(true);
#endif
        while (len_) {
          {
#ifdef PROFFIE_WAV_CACHE_SERVICE
            // Resume at the same sector after a miss. Leaving the PCM loop
            // always yields before any header read, seek, close or reopen.
            int bytes_read;
            for (;;) {
              if (!cache_only_) {
                bytes_read = ReadFile(file_.AlignRead(std::min<size_t>(len_, 512u)));
                break;
              }
              bytes_read = file_.ReadCached(buffer + 8, file_.AlignRead(std::min<size_t>(len_, 512u)));
              if (bytes_read > 0) break;
              YIELD();
            }
#else
            int bytes_read = ReadFile(file_.AlignRead(std::min<size_t>(len_, 512u)));
#endif
            if (bytes_read <= 0) goto fail;
            len_ -= bytes_read;
            end_ = buffer + 8 + bytes_read;
          }
          // Decode every complete frame, including the last one at EOF.
          // Only a partial frame needs to carry over to the next sector.
          while (end_ - ptr_ >= channels_ * bits_ / 8) {
#if defined(PROFFIE_WAV_WRITE_COVERAGE) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            // Native mono PCM needs neither conversion nor resampling.
            if (channels_ == 1 && bits_ == 16 && rate_ == AUDIO_RATE) {
              while (!to_read_) YIELD();
              int n = std::min<int>(to_read_, (end_ - ptr_) / 2);
              memcpy(dest_, ptr_, n * 2);
              ptr_ += n * 2;
              dest_ += n;
              to_read_ -= n;
              continue;
            }
#endif
            DecodeBytes();

            while (written_ < num_samples_) {
              // Preload should go to here...
              while (to_read_ == 0) YIELD();

              int n = std::min<int>(num_samples_ - written_, to_read_);
              memcpy(dest_, samples_ + written_, n * 2);
              dest_ += n;
              written_ += n;
              to_read_ -= n;
            }
            written_ = num_samples_ = 0;
          }
          if (ptr_ < end_) {
            memmove(buffer + 8 - (end_ - ptr_),
                    ptr_,
                    end_ - ptr_);
          }
          ptr_ = buffer + 8 - (end_ - ptr_);
#ifdef PROFFIE_WAV_WRITE_COVERAGE
          // Only the partial frame remains if the next sector misses.
          end_ = buffer + 8;
#endif
        }
#ifdef PROFFIE_WAV_CACHE_SERVICE
        decoding_.set(false);
#endif
        YIELD();
      }

      // A looping file without any data must not rewind indefinitely
      // in this invocation of the decoder.
      if (!sample_bytes_.get()) goto fail;
      run_.set(false);
      continue;

  fail:
#ifdef PROFFIE_WAV_CACHE_SERVICE
      decoding_.set(false);
#endif
      // A retry or following effect must not spin on a poisoned reader.
      effect_.set(nullptr);
      Close();
      run_.set(false);
      YIELD();
    }

    STATE_MACHINE_END();
  }

public:
#ifdef PROFFIE_WAV_CACHE_SERVICE
  bool CanDecodeCached() const {
    return decoding_.get() && run_.get() && file_.CanReadCached();
  }
#ifdef PROFFIE_WAV_WRITE_COVERAGE
  bool NativePCM() const {
    return CanDecodeCached() && channels_ == 1 && bits_ == 16 && rate_ == AUDIO_RATE;
  }
  // Inspect only while PendSV cannot advance the decoder. Never count
  // beyond the current PCM chunk or a failed reader.
  unsigned CachedSamples() const {
    if (!NativePCM() || file_.Failed()) return 0;
    return num_samples_ - written_ + (end_ - ptr_ + file_.CachedBytes(len_)) / 2;
  }
#endif
  void UseCacheOnly(bool enabled) { cache_only_ = enabled; }
  bool Prefetch(unsigned pass) {
    const unsigned limit = file_.PrefetchPasses();
    if (pass >= limit) return false;
    file_.Prefetch();
    return pass + 1 < limit;
  }
#endif
  // Called from interrupt handler.
  int read(int16_t* dest, int to_read) override {
    SCOPED_PROFILER();
#ifdef PROFFIE_WAV_CACHE_SERVICE
    if (cache_only_ && !CanDecodeCached()) return 0;
#endif
    dest_ = dest;
    to_read_ = to_read;
    loop();
#ifdef PROFFIE_WAV_CACHE_SERVICE
    if (!run_.get() && !effect_.get()) {
      if (!cache_only_) file_.ReleaseIdleCache();
      // A stop while decoding must win over the coroutine's next yield.
      state_machine_.reset_state_machine();
      written_ = num_samples_ = 0;
      return 0;
    }
#endif
    return dest_ - dest;
  }

  bool eof() const override {
#ifdef PROFFIE_WAV_CACHE_SERVICE
    // A DMA stop can race a RAM-only refill. Leave the producer eligible
    // for one unlocked pass so idle file handles can be released.
    if (cache_only_) return false;
#endif
    return !run_.get();
  }

  // Length, seconds.
  float length() const {
    return (float)(sample_bytes_.get()) * 8 / (bits_ * rate_ * channels_);
  }

  // Current position, seconds.
  float pos() const {
    if (!isPlaying()) return 0.0;
    return (float)(sample_bytes_.get() - len_ + end_ - ptr_) * 8 / (bits_ * rate_ * channels_);
  }

  void Close() {
    file_.Close();
    old_file_id_ = new_file_id_ = Effect::FileID();
  }

  const char* filename() const {
    return filename_;
  }

  Effect::FileID current_file_id() const {
    return new_file_id_;
  }

  void dump() {
    STDOUT << " run=" << run_.get()
           << " filename=" << filename()
           << " pos=" << pos()
           << " len=" << length()
           << "\n";
  }

private:
  POAtomic<bool> run_;
  POAtomic<Effect*> effect_;
  // If we're playing from an Effect, this file ID is the file we're actually playing.
  Effect::FileID new_file_id_;
  Effect::FileID old_file_id_;
  char filename_[128];
  int16_t* dest_ = nullptr;
  int to_read_ = 0;
  int tmp_;
  float start_ = 0.0;

  int rate_;
  uint8_t channels_;
  uint8_t bits_;

  bool wav_;

#ifdef PROFFIE_WAV_CACHE_SERVICE
  POAtomic<bool> decoding_{false};
  bool cache_only_ = false;
#endif
  WavFileReader file_;

  size_t len_ = 0;
  POAtomic<size_t> sample_bytes_;
  unsigned char* ptr_;
  unsigned char* end_;
  unsigned char buffer[512 + 8]  __attribute__((aligned(4)));

  // Number of samples_ in samples that has been
  // sent out already.
  int written_ = 0;

  // Number of samples in samples_
  int num_samples_ = 0;
  int16_t samples_[32];
};

#endif
