#ifndef SOUND_AUDIO_WRITE_RESERVE_H
#define SOUND_AUDIO_WRITE_RESERVE_H

#ifdef PROFFIE_WAV_WRITE_RESERVE

// Optional for a sustained transfer with stable playback. The DMA callback
// remains the only mixer consumer. It renders up to two blocks into the
// existing WAV pool and plays the oldest. End() drains in order. Effects,
// stops and volume changes can take up to 185 callbacks to become audible.
class AudioWriteReserve {
  using Reader = WavFileReader;
  static constexpr unsigned block_bytes = AUDIO_BUFFER_SIZE * sizeof(int16_t);
  static constexpr unsigned blocks = (Reader::reserve_bytes - 2) / block_bytes;
  static_assert(blocks > 1 && blocks <= 255, "Reserve block index must fit");
  static uint8_t* storage() { return Reader::pool_ + sizeof(Reader::pool_) - Reader::reserve_bytes; }
  static uint8_t& head() { return storage()[blocks * block_bytes]; }
  static uint8_t& count() { return storage()[blocks * block_bytes + 1]; }

  static bool Playing() {
    for (auto& player : wav_players)
      if (player.isPlaying()) return true;
    return false;
  }

  static bool CanRender() {
    bool playing = false;
    for (auto& player : wav_players) {
      if (!player.isPlaying()) continue;
      if (player.buffered() < AUDIO_BUFFER_SIZE) return false;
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
        !dac.isOnForWrite() || !CanRender()) return false;
    AudioStreamWork::LockSD_nomount(true);
    Reader::Redistribute(Reader::reserve_bytes);
    head() = count() = 0;
    __atomic_store_n(&Reader::layout_, Reader::reserved, __ATOMIC_RELEASE);
    AudioStreamWork::LockSD_nomount(false);
    return true;
  }

  // Check before each chunk while unlocked. A false result gives the
  // scheduler time to recover. It never indicates a completed write.
  static bool Ready() {
    return (Reader::Layout() & (Reader::reserved | Reader::draining)) == Reader::reserved &&
        __atomic_load_n(&count(), __ATOMIC_ACQUIRE) >= blocks - 12;
  }

  // Claim only an already mounted card. The queued output covers the
  // transaction, so the ordinary per-voice read-ahead pass is unnecessary.
  // Release once with LOCK_SD(false), including after a short write.
  static bool TryLock() {
    if (__get_IPSR() || AudioStreamWork::sd_is_locked() || !Ready() ||
        !LSFS::IsMounted() || AvoidIdleSDAccess()) return false;
    AudioStreamWork::LockSD_nomount(true);
    if (Ready() && dosfs_volume.state == DOSFS_VOLUME_STATE_MOUNTED) return true;
    AudioStreamWork::LockSD(false);
    return false;
  }

  static void End() {
    if (Active()) __atomic_fetch_or(&Reader::layout_, Reader::draining, __ATOMIC_RELEASE);
  }

  // Called on shutdown after the DAC has stopped or by the last callback.
  static void Reset() {
    if (Active()) __atomic_store_n(&Reader::layout_, Reader::pending, __ATOMIC_RELEASE);
  }

  // Use the DAC's own output block as scratch. No additional PCM arrays.
  static int Read(int16_t* data) {
    if (!Active()) return dynamic_mixer.read(data, AUDIO_BUFFER_SIZE);
    unsigned n = count(), start = head();
    const bool drain = Reader::Layout() & Reader::draining;
    if (!drain) {
      for (int i = 0; i < 2 && n < blocks && CanRender(); ++i) {
        dynamic_mixer.read(data, AUDIO_BUFFER_SIZE);
        const unsigned tail = (start + n) % blocks;
        memcpy(storage() + tail * block_bytes, data, block_bytes);
        ++n;
      }
    }
    if (!n) {
      if (drain || !Playing()) Reset();
      return dynamic_mixer.read(data, AUDIO_BUFFER_SIZE);
    }
    memcpy(data, storage() + start * block_bytes, block_bytes);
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
