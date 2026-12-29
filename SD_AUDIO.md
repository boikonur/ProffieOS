# SD playback and settings

Use this 8.10 branch with the [matching board core](https://github.com/boikonur/arduino-proffieboard/tree/02941c2947f0e14e2c4f688a951f2d74a0c49af6). Rebuild the sketch with your own configuration. No card model, speed-class setting, preformatted scratch area or change to the on-card file format is required. The filesystem and transport still determine which cards and formats can mount.

## Playback

The normal mixer still uses **512 samples per player**. On a V3 with the matching core the WAV reader reserves one **24 KiB** pool, down from 32 KiB. No heap allocation is needed for the pool. Check the linked image and stack and heap headroom with your own configuration.

Open files share the pool in whole 512-byte sectors. With one file, half stays available for a second voice. As voices start and stop, the reader redistributes space before normal reading or preparing the next foreground lock. Retained files keep their logical offsets. A changed slice can require a seek and refill, especially on fragmented media.

| Cached voices | Input space per voice | Mono 44.1 kHz, 16-bit, full slice |
| ---: | ---: | ---: |
| 1–2 | 12 KiB | 139 ms |
| 3 | 8 KiB | 93 ms |
| 4 | 6 KiB | 70 ms |
| 5 | 4.5–5 KiB | 52–58 ms |
| 6 | 4 KiB | 46 ms |
| 7 | 3–3.5 KiB | 35–41 ms |

These times describe the input bytes in a **full** slice. Stereo halves them. Less data can be available, and a card can stall longer. Opening another file or crossing a loop boundary can require unlocked service. Count shortfalls on each voice independently, even when the mixed output sounds continuous.

During an outer foreground SD lock, read-ahead gives each active voice a turn before making another pass. A pass issues at most one read of up to 2 KiB per voice. Large slices batch refills to reduce competition with the writer. PendSV decodes published bytes while the foreground owns storage. A miss waits for unlock. File operations stay out of the locked decoder.

## Choosing a write policy

Prefer `TryLockSDForBackgroundWrite()` for work that can wait for silence. On STM32L4 with audio and SD, it refuses busy, unmounted or USB-owned storage. On refusal keep the data and offset unchanged and return to the main loop. A successful call owns one lock. Check the target volume, write and check the result, then release with `LOCK_SD(false)` even on failure. On V3, automatic global saves use this guard on mounted cards. V1 and V2 retain the previous idle-save checks and lock sequence to preserve their smaller builds.

### Sustained transfers with stable audio

Use `AudioWriteReserve` on V3 **only for stable WAV playback**. It needs a shared pool of at least 24 KiB, the native 16-bit mono mixer output and player rings that hold at least 396 samples. The stock 512-sample rings work unchanged. Ordinary foreground writes remain synchronous and use no mixed reserve. Separate line outputs and floating-point filters retain normal playback.

| Change while the reserve is active | When it reaches the mixer output |
| --- | --- |
| Master gain, including mute | Next output block after the mixer receives the change |
| Beeper and Talkie | Read live on each output block, with their own synthesis timing |
| WAV starts, stops, fades and per-player volume | After already queued audio, up to 151 blocks (150.7 ms) for native mono with the matching core, otherwise up to 155 blocks (154.65 ms) |

A callback renders 44 samples in about 1 ms of **audio time**. The SD operation can still block foreground commands. DMA and the output hardware add their own delay. WAV player positions can run ahead of the sound. Leave the reserve off for reactive saber actions.

The mixer queues the lossless signed 19-bit sum of the seven WAV inputs. Each 44-sample block occupies 105 bytes. The DMA callback can prepare two blocks and emits the oldest. It adds the live inputs and applies compression and master gain exactly once at output. The same 16 KiB of the existing WAV pool holds 156 block positions and the indices, leaving 8 KiB for input at the default setting. At `Begin()`, the reserve selects the shorter queue only if all active files are cached 44.1 kHz, 16-bit mono PCM and the core exposes `cachedBytes()`. Other formats and earlier reserve-capable cores retain the 155-block limit.

Poll `TryLock()` from the main loop. It needs nine blocks in every active player and at least 150 future blocks (154 on the longer queue). It primes the readers in batches and repeats the checks. The shorter queue also counts playable samples in the decoder and published input per voice. Each voice needs 167 blocks of total coverage before the first chunk and 168 before the second. At most three may have fewer than 171. This leaves time to refill readers after a long hold. A refusal can therefore include card reads. The locked decoder consumes only published cache data. Return to the main loop after refusal so the players can refill.

Example for a mounted volume and an open, checked file, with ownership retained by the same foreground transfer. Call `Begin()` once while stable WAVs are playing. If it returns false, defer the transfer. When it succeeds use a poll function like this for each already prepared, aligned 4 KiB chunk. Put the example in a header included after the audio declarations so Arduino does not generate a prototype ahead of the enum.

```cpp
#if defined(PROFFIE_WAV_WRITE_RESERVE) && defined(DOSFS_HAS_WAIT_WRITE)
enum class ChunkResult { RetryLater, One, Two, Failed };
ChunkResult PollWrite(F_FILE* file, const uint8_t* bytes,
                      const uint8_t* next = nullptr) {
  if (!AudioWriteReserve::TryLock()) return ChunkResult::RetryLater;
  long n = f_write(bytes, 1, 4096, file);
  bool paired = false;
#ifdef PROFFIE_WAV_WRITE_COVERAGE
  if (next && n == 4096 && !f_error(file) && AudioWriteReserve::CanContinue()) {
    paired = true;
    n = f_write(next, 1, 4096, file);
  }
#endif
  int status = f_wait_write(file);
  LOCK_SD(false);
  if (n != 4096 || status != F_NO_ERROR) return ChunkResult::Failed;
  return paired ? ChunkResult::Two : ChunkResult::One;
}
#endif
```

For forward writes to an existing scratch file, DOSFS accepts `f_open(path, "r+S")`. This lets adjacent requests share a sequential transfer where the file layout and device permit it. Use the same completion checks with ordinary `r+` or exclusive creation (`wx`). A sequential hint does not guarantee physically contiguous space.

Pass `next` only when the adjacent chunk for this file is already in memory. It is optional. No second buffer is allocated by the reserve. Only the foreground owner of a successful `TryLock()` may call `CanContinue()`, once after a successful first write. It checks available audio again without touching the card. Do no other file work under this lock.

Advance by 4 KiB for `One` or 8 KiB for `Two`. Leave the offset unchanged for `RetryLater`. On `Failed`, either chunk may be on disk, even with a short count or delayed error. Stop and verify the file before deciding how to recover. Length alone cannot establish that the data is correct. The matching core's `f_wait_write` collects deferred device status while the writer still owns storage. It does not flush partial sectors or directory changes. Handle file creation, reservation, flush and close separately and check all results. Use the same admission rule for the final transaction or finish at idle.

Bound the total wait for a chunk. Cancel or defer on timeout, card change or EOF. Keep servicing audio with interrupts enabled. Call `AudioWriteReserve::End()` once on **every** exit after a successful start, including errors. It drains queued blocks asynchronously. `Active()` stays true until the last block or shutdown. Do not reuse the output for another transaction during the drain.

This is independent of make and speed class. A card that cannot sustain the reads may never become ready. A single stall longer than the available reserve can still cause a shortfall. Seven mono WAV readers cannot keep seven separate 139 ms input histories in 24 KiB. Their combined output fits because it contains just one sample per output time.

## Configuration

Set overrides in `CONFIG_TOP` before compiling. The default pool needs no extra defines.

| Option | Effect |
| --- | --- |
| `WAV_READ_AHEAD_POOL_BYTES` | V3 shared budget with the matching core. Use a multiple of 512 with at least one sector per player. Set to 0 for ordinary reads. A smaller pool shortens the time available during writes. |
| `WAV_READ_AHEAD_BYTES` or `WAV_READ_AHEAD_FILES` | Either explicit override selects fixed slots instead of sharing the pool. On V3 the unspecified value defaults to 16,384 bytes or 2 files. Additional voices use ordinary reads. Set either to 0 to disable the cache. |
| `DISABLE_DEFERRED_SAVES` | Use the previous automatic save scheduling. Checked writes and WAV settings remain independent. |

V1 and V2 default to ordinary reads. Older prefetch-capable V3 cores use two fixed 16 KiB slots. The earlier buffered-only V3 core defaults to 2 KiB per slot and has no RAM refill during a lock. Without the reader header or with SerialFlash enabled, playback uses the ordinary reader. For an opt-out across core versions, define `WAV_READ_AHEAD_BYTES` as 0. General file reads and isolated random 512-byte requests keep their existing behavior.

## What gets saved

With audio, SD and the matching DeferredSave header, automatic updates to enabled `SAVE_VOLUME`, `SAVE_BLADE_DIMMING` and `SAVE_CLASH_THRESHOLD` settings share one latest snapshot. `SAVE_STATE` enables volume and dimming. A change back to the last saved value cancels the write. Explicit saves and ordered preset edits remain synchronous. They can still block playback.

The snapshot waits for idle audio, an available volume and an unlocked writer. The product and volume serial must match the restored card. These values can coincide across cards. Stop playback and let the save finish before disconnecting or swapping media. **Power loss or reset discards pending values.** A write failure retains the change for explicit retry. If restore cannot distinguish a missing slot from a read failure, check the media and restore again before saving. A fallback value may still be available for playback.

A successful save requires the payload, alternating header and final file operations to succeed. Neither an acknowledged close nor two copies guarantees recovery from a power loss inside the card.

## Manual regression checks

Use a backed-up test volume and unused filenames. Keep the original firmware, settings and a record of free space. Run injected faults on simulated storage.

1. Play known mono and stereo files with odd-length metadata and exact frame endings. Verify the last frame, rewind and transition to another effect. Empty or partial-frame loops must stop. Interrupt a read with a stop and start a different clip. Check for stale samples and leaked slots.
2. With two active mono files, grow and overwrite a 16 MiB scratch file in 4 KiB requests. Repeat with a reserved file, then close, remount and compare every byte. Count missing samples per voice, DMA errors and filesystem calls from locked decoder service. Repeat at both supported SD clocks. Add a controlled foreground delay with interrupts enabled and record it separately from card timings. Beyond cache capacity verify recovery and byte order.
3. Edit volume repeatedly during playback and once with storage locked. Expect no write until idle, then one new valid generation. Remount and verify the restored volume. Repeat for the alternate slot, revert an edit and test unavailable media. Simulate short reads, write, seek, flush and close errors. Check the last good copy and ensure the main loop does not continuously retry.
4. Repeat with three through seven distinct WAV files and stagger the starts. Stop five of seven players, then immediately acquire the lock. Check the remaining pair recovers the larger slices with no stale samples. Restart the other five and verify offsets and byte order. Repeat at 16, 20, 22 and 24 KiB in simulation, then with fixed slots and caching disabled.
5. On a backed-up card, repeat the sustained writes with files longer than each test. Exclude runs that reach EOF. For a stress comparison add two foreground waits per pass with interrupts enabled, using 20 ms at seven voices, 45 ms at four and 120 ms at two. Record misses separately from runs without injected waits. Repeat on other supported media, including fragmented files and physical SPI boards. Verify contents before deleting only test files, then recheck the volume and restore the board.
6. While the queue is full, mute master gain for one block. Require zero samples throughout that block and normal output on the next one. Check for a second unintended mute when the queue drains. Compare beeps, speech, changing gain, partial reads and full-scale sums with direct playback. Change one WAV voice alone and count the queued blocks that play before its change.
7. Run seven simultaneous 44.1 kHz mono files with ordinary growth, overwrite and a reopened reserved file. Add separate pairs of 138.55 and 155 ms waits with interrupts enabled. Verify every remounted file, decoder continuity and the order of queued sums. Record admission delays, callback timing and failures separately. Test cancellation, media removal and holds beyond capacity in simulation.
8. Compare single chunks and adjacent pairs at the same clock, size and hold schedule. Log waits, completed bytes, read counts, queue depth, missed samples and total wall time including startup and drain. Compare the full file after remount. Reject nested, unmounted, draining and low-coverage continuations. Inject short and delayed failures on either chunk. Check the caller always waits once, unlocks once and stops on failure.
9. Vary data offsets, sector tails, active readers and sample rates. Check the short queue starts only with native mono. Compare all seven-input sums, extreme signs, ring wrap, full drain and subsequent playback against direct output. Count failures after unlock and after the reserve drains as well as during a hold. Compare linked RAM and interrupt stack with both supported compilers.
