# SD playback and settings

Use this 8.10 branch with the [matching board core](https://github.com/boikonur/arduino-proffieboard/tree/bf35bb7362a969cd7708a93bae7901b344c5bb60). Rebuild the sketch with your own configuration. No card model, speed-class setting, preformatted scratch area or change to the on-card file format is required. The filesystem and transport still determine which cards and formats can mount.

## Playback

The normal mixer still uses **512 samples per player**. On a V3 with the matching core the WAV reader reserves one **24 KiB** pool, down from 32 KiB. No heap allocation is needed for the pool. Check the linked image and stack and heap headroom with your own configuration.

Open files share the pool in whole 512-byte sectors. With one file, half stays available for a second voice. As voices start and stop, the reader redistributes space before normal reading or preparing the next foreground lock. Retained files keep their logical offsets. A changed slice can require a seek and refill, especially on fragmented media.

| Cached voices | Input space per voice | Mono 44.1 kHz, 16-bit, full slice |
| ---: | ---: | ---: |
| 1â€“2 | 12 KiB | 139 ms |
| 3 | 8 KiB | 93 ms |
| 4 | 6 KiB | 70 ms |
| 5 | 4.5â€“5 KiB | 52â€“58 ms |
| 6 | 4 KiB | 46 ms |
| 7 | 3â€“3.5 KiB | 35â€“41 ms |

These times describe the input bytes in a **full** slice. Stereo halves them. Less data can be available, and a card can stall longer. Opening another file or crossing a loop boundary can require unlocked service. Count shortfalls on each voice independently, even when the mixed output sounds continuous.

During an outer foreground SD lock, read-ahead gives each active voice a turn before making another pass. A pass issues at most one read of up to 2 KiB per voice. Large slices batch refills to reduce competition with the writer. PendSV decodes published bytes while the foreground owns storage. A miss waits for unlock. File operations stay out of the locked decoder.

## Choosing a write policy

Prefer `TryLockSDForBackgroundWrite()` for work that can wait for silence. On STM32L4 with audio and SD, it refuses busy, unmounted or USB-owned storage. On refusal keep the data and offset unchanged and return to the main loop. A successful call owns one lock. Check the target volume, write and check the result, then release with `LOCK_SD(false)` even on failure. On V3, automatic global saves use this guard on mounted cards. V1 and V2 retain the previous idle-save checks and lock sequence to preserve their smaller builds.

### Sustained transfers with stable audio

The optional `AudioWriteReserve` API supports V3 with a shared pool of at least 24 KiB and the native 16-bit mono mixer output. It does not change ordinary foreground locks or the timing of interactive effects outside a transfer. Enable it **only during stable playback** where up to about 185 ms of added control, fade and sound latency is acceptable. The player position and mix levels then describe audio ahead of the speaker. Do not select this mode for reactive saber actions. Separate line outputs and floating-point filters retain normal playback.

The DMA callback mixes up to two blocks of 44 samples and plays the oldest. It borrows 16 KiB from the existing input pool, leaving 8 KiB for the WAV readers at the default setting. The same callback and player rings serve both modes. The queue holds up to 185 future blocks. Each new transaction requires at least 174 blocks at the readiness check. The foreground returns to the loop between attempts so ordinary file service can replenish the queue.

Example for a mounted volume and an open, checked file, with ownership retained by the same foreground transfer. Call `Begin()` once while stable WAVs are playing. If it returns false, defer the transfer. When it succeeds use a poll function like this for each already prepared, aligned 4 KiB chunk. Put the example in a header included after the audio declarations so Arduino does not generate a prototype ahead of the enum.

```cpp
#if defined(PROFFIE_WAV_WRITE_RESERVE) && defined(DOSFS_HAS_WAIT_WRITE)
enum class ChunkResult { RetryLater, Done, Failed };
ChunkResult PollWrite(F_FILE* file, const uint8_t* bytes) {
  if (!AudioWriteReserve::TryLock()) return ChunkResult::RetryLater;
  long n = f_write(bytes, 1, 4096, file);
  int status = f_wait_write(file);
  LOCK_SD(false);
  return n == 4096 && status == F_NO_ERROR
      ? ChunkResult::Done : ChunkResult::Failed;
}
#endif
```

Advance only on success. A short write may have changed the file. Stop and inspect it instead of blindly resending the chunk. The matching core's `f_wait_write` collects deferred device status while the writer still owns storage. It does not flush partial sectors or directory changes. Handle file creation, reservation, flush and close separately and check all results. Use the same admission rule for the final transaction or finish at idle.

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
