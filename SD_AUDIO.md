# SD playback and settings

Use this 8.10 branch with the [matching board core](https://github.com/boikonur/arduino-proffieboard/tree/a0115fd233b4a403d54c6cf3922b354b28effd45). Rebuild the sketch with your own configuration. No card model, speed-class setting, preformatted scratch area or change to the on-card file format is required. The filesystem and transport still determine which cards and formats can mount.

## Playback

The normal mixer still uses 512 samples per player. With the new core a V3 reserves **two 16 KiB slots** for WAV input in addition to the mixer buffers. Account for 32 KiB of static storage plus bookkeeping in the linker map. Check stack and heap headroom with your actual configuration.

During an outer foreground SD lock, the owner can top up each active slot in bounded reads. PendSV may decode already published bytes into the player while the owner is waiting for storage. A cache miss waits for the unlock. Only the foreground owner touches the card during that interval. Opening a file, crossing a loop boundary and parsing another header can still require unlocked service.

A full slot represents about 186 ms of 44.1 kHz mono 16-bit input, or 93 ms in stereo. These figures are upper bounds for the bytes in that slot. A refill can start with less data, a card can stall longer, and new voices beyond the available slots use the ordinary reader. A short voice can be masked by a healthy second voice, so measure each one independently.

Set any overrides in the configuration's `CONFIG_TOP` section before compiling.

| Option | Effect |
| --- | --- |
| `WAV_READ_AHEAD_BYTES` | Bytes per slot in multiples of 512. Set to 0 for ordinary reads. V1 and V2 default to 0 to conserve RAM. |
| `WAV_READ_AHEAD_FILES` | Simultaneous cached files. The default is 2. Set to 0 to disable the pool. |
| `DISABLE_DEFERRED_SAVES` | Use the previous automatic save scheduling. Checked writes and WAV settings remain independent. |

With the earlier buffered core, V3 defaults to 2 KiB per slot and has no refill from RAM during a lock. Without the reader header, or with SerialFlash enabled, playback uses the ordinary reader. General file reads and isolated random 512-byte requests keep their existing behavior.

## What gets saved

With audio, SD and the matching DeferredSave header, automatic updates to enabled `SAVE_VOLUME`, `SAVE_BLADE_DIMMING` and `SAVE_CLASH_THRESHOLD` settings share one latest snapshot. `SAVE_STATE` enables volume and dimming. A change back to the last saved value cancels the write. Explicit saves and ordered preset edits remain synchronous. They can still block playback.

The snapshot waits for idle audio, an available volume and an unlocked writer. The product and volume serial must match the restored card. These values can coincide across cards. Stop playback and let the save finish before disconnecting or swapping media. **Power loss or reset discards pending values.** A write failure retains the change for explicit retry. If restore cannot distinguish a missing slot from a read failure, check the media and restore again before saving. A fallback value may still be available for playback.

A successful save requires the payload, alternating header and final file operations to succeed. Neither an acknowledged close nor two copies guarantees recovery from a power loss inside the card.

## Manual regression checks

Use a backed-up test volume and unused filenames. Keep the original firmware, settings and a record of free space. Run injected faults on simulated storage.

1. Play known mono and stereo files with odd-length metadata and exact frame endings. Verify the last frame, rewind and transition to another effect. Empty or partial-frame loops must stop. Interrupt a read with a stop and start a different clip. Check for stale samples and leaked slots.
2. With two active mono files, grow and overwrite a 16 MiB scratch file in 4 KiB requests. Repeat with a reserved file, then close, remount and compare every byte. Count missing samples per voice, DMA errors and filesystem calls from locked decoder service. Repeat at both supported SD clocks. Add a controlled foreground delay with interrupts enabled and record it separately from card timings. Beyond cache capacity verify recovery and byte order.
3. Edit volume repeatedly during playback and once with storage locked. Expect no write until idle, then one new valid generation. Remount and verify the restored volume. Repeat for the alternate slot, revert an edit and test unavailable media. Simulate short reads, write, seek, flush and close errors. Check the last good copy and ensure the main loop does not continuously retry.
4. Occupy both slots, open a third voice, and repeat with caching disabled. Check ordinary reads and configuration compatibility. Repeat on other supported media, including fragmented files and SPI builds. Verify file contents before deleting only test files, then recheck the original volume and restore the board.
