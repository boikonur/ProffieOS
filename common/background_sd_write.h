#ifndef COMMON_BACKGROUND_SD_WRITE_H
#define COMMON_BACKGROUND_SD_WRITE_H

#if defined(ARDUINO_ARCH_STM32L4) && defined(ENABLE_AUDIO) && defined(ENABLE_SD)

// SDActive() covers other storage consumers such as video. The amplifier
// check includes active WAV players and samples still in their output rings.
inline bool BackgroundSDWriteBusy() {
  return __get_IPSR() || AmplifierIsActive() || AudioStreamWork::SDActive() ||
         AvoidIdleSDAccess();
}

// For retryable work in the foreground loop. Never wait for audio, mount
// media or prime readers here. On false keep the data and offset unchanged
// and retry on a later loop. On true check the intended volume, perform one
// bounded operation, check its result and release with LOCK_SD(false).
inline bool TryLockSDForBackgroundWrite() {
  if (AudioStreamWork::sd_is_locked() || BackgroundSDWriteBusy() ||
      !LSFS::IsMounted()) return false;
  AudioStreamWork::LockSD_nomount(true);
  // An interrupt may have started playback between the checks and the lock.
  if (!BackgroundSDWriteBusy() && LSFS::IsMounted() &&
      dosfs_volume.state == DOSFS_VOLUME_STATE_MOUNTED) return true;
  LOCK_SD(false);
  return false;
}

#endif
#endif
