#ifndef SOUND_AUDIO_STREAM_WORK_H
#define SOUND_AUDIO_STREAM_WORK_H

#include "../common/atomic.h"
#include "../common/circular_buffer.h"

// AudioStreamWork is a linked list of classes that would like to
// do some work in a software-triggered interrupt. This is used to
// let audio processing preempt less important tasks.
#define IRQ_WAV 55

class AudioStreamWork;
AudioStreamWork* data_streams;

class AudioStreamWork {
public:
  AudioStreamWork() {
    next_ = data_streams;
    data_streams = this;
#ifdef TEENSYDUINO
    NVIC_SET_PRIORITY(IRQ_WAV, 240);
    _VectorsRam[IRQ_WAV + 16] = &ProcessAudioStreams;
    NVIC_ENABLE_IRQ(IRQ_WAV);
#endif    
  }
  ~AudioStreamWork() {
    for (AudioStreamWork** d = &data_streams; *d; d = &(*d)->next_) {
      if (*d == this) {
        *d = next_;
        return;
      }
    }
  }

#ifdef ESP32

  static void FillBufferTask(void* unused) {
    while (true) {
      ProcessAudioStreams();
    }
  }

  static POAtomic<bool> task_created_;
  static void scheduleFillBuffer() {
    if (!task_created_.exchange(true)) {
      TaskHandle_t xHandle = NULL;
      xTaskCreatePinnedToCore(FillBufferTask, "SDReadTask", 20000, nullptr, tskIDLE_PRIORITY, &xHandle, 0);
    }
    fill_buffers_pending_.set(true);
  }

#else
  static void scheduleFillBuffer() {
#ifdef ARDUINO_ARCH_STM32L4
    if (fill_buffers_pending_.cas(false, true) &&
        !armv7m_pendsv_enqueue((armv7m_pendsv_routine_t)ProcessAudioStreams, NULL, 0)) {
      // The queue was full. Let the next audio callback request a refill.
      fill_buffers_pending_.set(false);
    }
#else
    bool enqueue = false;
    noInterrupts();
    if (!fill_buffers_pending_.get()) {
      fill_buffers_pending_.set(true);
      enqueue = true;
    }
    interrupts();
    if (enqueue) {
#ifdef TEENSYDUINO
      NVIC_TRIGGER_IRQ(IRQ_WAV);
#endif
    }
#endif
  }
#endif  // ESP32

  static void LockSD(bool locked) {
    if (locked) {
      sd_locked += 1;
      MountSDCard();
#ifdef ARDUINO_ARCH_STM32L4
      // Only a foreground transaction can be preempted by PendSV. Keep
      // mount/unmount and nested ownership changes outside this window.
      if (sd_locked.get() == 1 && !__get_IPSR()) {
        // A stopped voice can leave a pool resize pending. Reclaim its
        // space before allowing PendSV to access any retained slices.
        for (AudioStreamWork *d = data_streams; d; d = d->next_)
          d->PrepareCache();
        cache_service_.set(true);
        // Give every voice a turn before topping up any one of them.
        // Otherwise later players can drain while the first one fills.
        unsigned pass = 0;
        bool more;
        do {
          more = false;
          for (AudioStreamWork *d = data_streams; d; d = d->next_)
            more |= d->PrepareForLock(pass);
          ++pass;
        } while (more);
      }
#endif
    } else {
#ifdef ARDUINO_ARCH_STM32L4
      if (sd_locked.get() == 1) cache_service_.set(false);
#endif
      sd_locked -= 1;
#ifdef ARDUINO_ARCH_STM32L4
      if (!sd_locked.get()) scheduleFillBuffer();
#endif
    }
  }

  static void LockSD_nomount(bool locked) {
    sd_locked += locked ? 1 : -1;
  }
  
  static bool sd_is_locked() { return sd_locked.get() > 0; }

#ifdef PROFFIE_WAV_WRITE_COVERAGE
  static bool ServingCache() {
    return sd_locked.get() == 1 && cache_service_.get();
  }
#endif

  static void CloseAllOpenFiles() {
    for (AudioStreamWork *d = data_streams; d; d=d->next_)
      d->CloseFiles();
  }
  static bool SDActive() {
    for (AudioStreamWork *d = data_streams; d; d=d->next_)
      if (d->IsActive())
	return true;
    return false;
  }
protected:
#ifdef ARDUINO_ARCH_STM32L4
  virtual void PrepareCache() {}
  // At most one transfer per pass. Implementations must bound the
  // number of passes even when the interrupt keeps consuming data.
  virtual bool PrepareForLock(unsigned) { return false; }
  virtual void FillFromCache() {}
#endif
  virtual bool FillBuffer() = 0;
  virtual bool IsActive() { return false; }
  virtual void CloseFiles() = 0;
  virtual size_t space_available() = 0;

private:
  static void ProcessAudioStreams() {
    ScopedCycleCounter cc(wav_interrupt_cycles);
    if (sd_locked.get()) {
#ifdef ARDUINO_ARCH_STM32L4
      if (sd_locked.get() == 1 && cache_service_.get()) {
        // Never call a filesystem-backed FillBuffer here. Only consumers
        // with a strictly memory-only implementation can make progress.
        for (AudioStreamWork *d = data_streams; d; d = d->next_)
          d->FillFromCache();
      }
#endif
      fill_buffers_pending_.set(false);
      return;
    }
    Looper::CheckFrozen();
#ifdef PROFFIE_WAV_WRITE_COVERAGE
    // Let every voice move resident audio into its ring before any
    // single SD read can block the rest during catch-up.
    if (RenderingAhead()) {
      for (AudioStreamWork *d = data_streams; d; d = d->next_)
        d->FillFromCache();
    }
#endif
#if 1
    // Yes, it's a selection sort, luckily there's not a lot of
    // AudioStreamWork instances.
    int i;
    for (i = 0; i < 50; i++) {
#ifdef PROFFIE_WAV_WRITE_RESERVE
      // The mixer can run twice per callback while it builds a reserve.
      // Yield to queued timer work during long catch-up refills. The next
      // DMA callback schedules another pass even on a cache miss.
      if (i == 3 && RenderingAhead()) break;
#endif
      size_t max_space = 0;
      for (AudioStreamWork *d = data_streams; d; d=d->next_) {
	size_t space = d->space_available();
	if (i == 0) TRACE2(SWIRQ, "space=", space);
        max_space = std::max(max_space, space);
      }
      TRACE2(SWIRQ, "max_space=", max_space);
      if (max_space == 0) break;
      for (AudioStreamWork *d = data_streams; d; d=d->next_) {
        if (d->space_available() >= max_space) {
          d->FillBuffer();
	  TRACE2(SWIRQ, "after=", d->space_available());
	}
      }
    }
    TRACE2(SWIRQ, "i=", i);
#else
    for (int i = 0; i < 10; i++) {
      for (AudioStreamWork *d = data_streams; d; d=d->next_) {
        d->FillBuffer();
      }
    }
#endif
    fill_buffers_pending_.set(false);
  }

#ifdef ARDUINO_ARCH_STM32L4
  static POAtomic<bool> cache_service_;
#endif
  static POAtomic<uint32_t> sd_locked;
  static POAtomic<bool> fill_buffers_pending_;
  AudioStreamWork* next_;
};

#ifdef ARDUINO_ARCH_STM32L4
POAtomic<bool> AudioStreamWork::cache_service_(false);
#endif
POAtomic<uint32_t> AudioStreamWork::sd_locked (false);
POAtomic<bool> AudioStreamWork::fill_buffers_pending_(false);
#define LOCK_SD(X) AudioStreamWork::LockSD(X)

#ifdef ESP32
POAtomic<bool> AudioStreamWork::task_created_ (false);
#endif

#endif
