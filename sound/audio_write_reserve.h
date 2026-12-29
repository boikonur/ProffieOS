#ifndef SOUND_AUDIO_WRITE_RESERVE_H
#define SOUND_AUDIO_WRITE_RESERVE_H

#ifdef PROFFIE_WAV_WRITE_RESERVE

// Optional for a sustained transfer with stable playback. The DMA callback
// remains the only mixer consumer. It renders up to two blocks into the
// existing WAV pool and plays the oldest. End() drains in order. WAV
// changes wait behind queued blocks. Gain, beeps and speech stay live.
class AudioWriteReserve {
  using Reader = WavFileReader;
  static constexpr unsigned block_bytes = decltype(dynamic_mixer)::wav_block_bytes;
  static constexpr unsigned blocks = (Reader::reserve_bytes - 2) / block_bytes;
  static_assert(blocks > 2 && blocks <= 255, "Reserve block index must fit");
#ifdef PROFFIE_WAV_WRITE_COVERAGE
  static_assert(blocks > 151, "Need space for the compact reserve and output");
#endif
  static uint8_t* storage() { return Reader::pool_ + sizeof(Reader::pool_) - Reader::reserve_bytes; }
  static uint8_t& head() { return storage()[blocks * block_bytes]; }
  static uint8_t& count() { return storage()[blocks * block_bytes + 1]; }

  // The slot count and index addresses stay fixed while the queue
  // drains. Only the maximum number of future blocks changes.
  static unsigned Limit() {
#ifdef PROFFIE_WAV_WRITE_COVERAGE
    if (Reader::Layout() & Reader::compact) return 151;
#endif
    return blocks - 1;
  }

  static bool Playing() {
    for (auto& player : wav_players)
      if (player.isPlaying()) return true;
    return false;
  }

  static bool CanRender(int needed = AUDIO_BUFFER_SIZE) {
    bool playing = false;
    for (auto& player : wav_players) {
      if (!player.isPlaying()) continue;
      if (player.buffered() < needed) return false;
      playing = true;
    }
    return playing;
  }

public:
  static bool Active() { return Reader::Layout() & Reader::reserved; }

  // Call in foreground with the normal audio service running. Never move
  // a slice while a refill or a cache-only decoder could be using it.
  static bool Begin() {
    if (__get_IPSR() || AudioStreamWork::sd_is_locked() || Active() ||
        AUDIO_BUFFER_SIZE_BYTES < 9 * AUDIO_BUFFER_SIZE ||
        !dac.isOnForWrite() || !CanRender()) return false;
    AudioStreamWork::LockSD_nomount(true);
    Reader::Redistribute(Reader::reserve_bytes);
    head() = count() = 0;
    uint8_t layout = Reader::reserved;
#ifdef PROFFIE_WAV_WRITE_COVERAGE
    // Select once. Other input formats retain their previous margin.
    layout |= Reader::compact;
    for (auto& player : wav_players)
      if (player.isPlaying() && !player.NativePCM()) layout = Reader::reserved;
#endif
    __atomic_store_n(&Reader::layout_, layout, __ATOMIC_RELEASE);
    AudioStreamWork::LockSD_nomount(false);
    return true;
  }

  // Check before each chunk while unlocked. A false result gives the
  // scheduler time to recover. Check the rings and mixed queue first.
  // The actual write also needs the resident samples checked below.
  static bool Ready() {
    return (Reader::Layout() & (Reader::reserved | Reader::draining)) == Reader::reserved &&
        __atomic_load_n(&count(), __ATOMIC_ACQUIRE) >= Limit() - 1 && CanRender(9 * AUDIO_BUFFER_SIZE);
  }

  // Prime the readers on an already mounted volume. Interrupts may
  // consume the reserve during preparation, so check again afterwards.
  // Release once with LOCK_SD(false), including after a short write.
  static bool TryLock() {
    if (__get_IPSR() || AudioStreamWork::sd_is_locked() || !Ready() ||
        !LSFS::IsMounted() || AvoidIdleSDAccess() ||
        dosfs_volume.state != DOSFS_VOLUME_STATE_MOUNTED) return false;
    AudioStreamWork::LockSD(true);
    if (Ready() && Covered(167) && Ready() && LSFS::IsMounted() && !AvoidIdleSDAccess() &&
        dosfs_volume.state == DOSFS_VOLUME_STATE_MOUNTED) return true;
    AudioStreamWork::LockSD(false);
    return false;
  }

private:
  static __attribute__((noinline)) bool Covered(int minimum) {
#ifdef PROFFIE_WAV_WRITE_COVERAGE
    if (!(Reader::Layout() & Reader::compact)) return true;
    // Nested ownership pauses the cache-only decoder. DMA continues.
    // Count queued audio first, then each ring so a concurrent callback
    // cannot count a block both before and after it is mixed.
    AudioStreamWork::LockSD_nomount(true);
    const int queued = __atomic_load_n(&count(), __ATOMIC_ACQUIRE) * AUDIO_BUFFER_SIZE;
    unsigned urgent = 0;
    bool ok = true;
    for (auto& player : wav_players) {
      if (!player.isPlaying()) continue;
      const int samples = queued + player.buffered() + int(player.CachedSamples());
      // Allow recovery time for several readers after a long hold.
      // One refill pass can prioritize only a few empty rings.
      if (samples < minimum * AUDIO_BUFFER_SIZE ||
          (samples < 171 * AUDIO_BUFFER_SIZE && ++urgent > 3)) {
        ok = false;
        break;
      }
    }
    AudioStreamWork::LockSD_nomount(false);
    return ok;
#else
    return true;
#endif
  }

public:
#ifdef PROFFIE_WAV_WRITE_COVERAGE
  // Only for the foreground owner after one full 4 KiB write. Recheck
  // without reading the card before appending one adjacent chunk. Always
  // collect the deferred result for the entire transaction before unlock.
  static bool CanContinue() {
    return !__get_IPSR() && AudioStreamWork::ServingCache() &&
        (Reader::Layout() & Reader::compact) && Ready() && Covered(168) && Ready() &&
        LSFS::IsMounted() && !AvoidIdleSDAccess() &&
        dosfs_volume.state == DOSFS_VOLUME_STATE_MOUNTED;
  }
#endif

  static void End() {
    if (Active()) __atomic_fetch_or(&Reader::layout_, Reader::draining, __ATOMIC_RELEASE);
  }

  // Called on shutdown after the DAC has stopped or by the last callback.
  static void Reset() {
    if (Active()) __atomic_store_n(&Reader::layout_, Reader::pending, __ATOMIC_RELEASE);
  }

  // Use the DAC's own output block as scratch. No additional PCM arrays.
  static int Read(int16_t* data) {
    int32_t sum[AUDIO_BUFFER_SIZE];
    if (!Active()) {
      dynamic_mixer.MixBlock(sum, data, AUDIO_BUFFER_SIZE);
      return AUDIO_BUFFER_SIZE;
    }
    unsigned n = count(), start = head();
    const bool drain = Reader::Layout() & Reader::draining;
    if (!drain) {
      const unsigned target = std::min(n + 2, Limit() + 1);
      while (n < target && CanRender()) {
        const unsigned tail = (start + n) % blocks;
        dynamic_mixer.MixWav(sum, data, storage() + tail * block_bytes);
        ++n;
      }
    }
    if (!n) {
      if (drain || !Playing()) Reset();
      dynamic_mixer.MixBlock(sum, data, AUDIO_BUFFER_SIZE);
      return AUDIO_BUFFER_SIZE;
    }
    dynamic_mixer.PlayWavMix(sum, data, storage() + start * block_bytes);
    head() = (start + 1) % blocks;
    __atomic_store_n(&count(), uint8_t(n - 1), __ATOMIC_RELEASE);
    if (drain && n == 1) Reset();
    // Dequeuing alone does not call the players. Keep PendSV running
    // when a slow reader prevented rendering or the queue is draining.
    AudioStreamWork::scheduleFillBuffer();
    return AUDIO_BUFFER_SIZE;
  }
};

static int ReadReservedAudio(int16_t* data) { return AudioWriteReserve::Read(data); }
static void ResetReservedAudio() { AudioWriteReserve::Reset(); }
static bool RenderingAhead() { return AudioWriteReserve::Active(); }
#endif
#endif
