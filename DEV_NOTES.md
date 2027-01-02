## Unreleased

Changes since auxlab2 1.0.0 · Requires the aux_engine device selection changes in `5c5ce67`

### 2026-12-30 · Audio devices and playback

- **Find device IDs.** Enter `#audioinputs` or `#audiooutputs` on its own line at the auxlab2 `AUX>` prompt. The same lists appear under **Settings → Audio Input Devices** and **Settings → Audio Output Devices**. The dialogs refresh when devices change. The console commands print a snapshot and are local to auxlab2.
- **Choose an output.** If output 2 is listed, `h = play(2, x)` plays once there and `h = play(2, x, 3)` plays three times. Both `play(x, 2)` and `x.play(2)` still play twice on the default output. An out-of-range ID leaves the current playback running.
- **Keep the selected output.** On an active buffered session, `h.play(y)` queues compatible audio on the same output. Use `h.resume()` after pausing. A bare `h.play()` remains invalid. For audio objects, `x.play` and `x.play()` now work inside UDFs as well as in the console.
- **Recording.** Capture duration now follows recorded frames. The final partial block is retained, and warm-up on the built-in Mac microphone is excluded from the requested duration at start and resume. Failed recording callbacks close the session without retrying.

#### Implementation and verification

- `MainWindow::runBuiltinShellCommand` handles both queries before launching a shell. The dialogs and console share `audioDeviceList()`. Recording and playback use the same `audioDevices(mode)` mapping. Input and output IDs are separate. Each list swaps the default into slot 0 so the first device remains reachable. Recheck IDs after changing hardware or defaults.
- `AuxEngineFacade` installs the optional device-start hook. `PlaybackSession` stores the resolved `QAudioDevice` so `openPlaybackSink()` can reuse it on resume without looking up a potentially reassigned ID. Graph and workspace playback still use the default output.
- See [playback and recording checks](MANUAL_CHECKLIST_AUXLAB2_GRAPHICS_PLAY_RECORD.md), sections 9–11. Device listing and recording changes landed in `4e4238b`, followed by output routing in `eaf4876`.

### 2026-12-24–26 · Playback callbacks and graphs

- `play(x, interval_ms, "callback_name"[, user])` delivers buffered playback updates based on frames processed by the output device. The [live waveform and spectrum example](examples/playback/README.md) clears its moving selection on natural completion and leaves the final detail plots visible. See the [callback implementation notes](PLAYBACK_CALLBACK_NOTES.md).
- F4 uses the same selection or visible range as graph playback with Space. The [echo cancellation examples](examples/aec/README.md) now use NLMS notation.

## 1.0.0

2026-11-23 · aux_engine 2.7.0

- **Progressive filtering.** Mono and aligned stereo signals retain their grouping and per-channel filter state. Run `y <- x.filt(b,a); plot(y); h=y.play` to filter, watch the waveform grow, and listen from the beginning. The workspace updates the duration and RMS as samples arrive. If playback catches up to the filter, it inserts silence and resumes at the first unplayed sample. The playback handle reports the underflow count and duration.
- **Block UDFs.** `progblocks` calls a named UDF once per audio window, passes both stereo channels together, and carries its result into the next call. The threshold detector example records the timestamps and filtered RMS levels of loud windows. Callbacks run one window per evaluator poll, so the duration of a callback affects console responsiveness. [Callback guide](PROGBLOCKS.md)
- **Acoustic echo cancellation (AEC).** The offline example uses normalized least mean squares (NLMS) to reduce simulated loudspeaker echo in a microphone signal. The progressive example carries the adaptive filter state across 100 ms windows. Start with 10 seconds at 8 kHz. Once the callback publishes its first window to `r`, `plot(r.h.completed)` and `play(r.h.completed)` follow the growing clean audio. [AEC setup and commands](examples/aec/README.md)
- **Progressive file loading.** Local WAV and MP3 reads publish decoded frames in blocks. Both stereo channels become available together. [Supported functions and examples](README.md#functions-that-support-progressive-mode)
- **File and URL playback.** `p = streamplay(path_or_url)` lets Qt Multimedia read and decode a local file or direct HTTP(S) media URL without loading the recording into the AUX workspace. Use `pause(p)`, `resume(p)`, and `stop(p)` for transport. The tested macOS backend requires HTTP byte-range support for remote WAV playback.
- **Console migration.** Replace `<~` with `<-`. The outermost call determines whether the result grows in blocks or appears once at completion. Clearing or reassigning the destination prevents a late job from overwriting it. [Console examples](README.md#nonblocking-assignment-with--)

2026-10-08 0.9.9.c 2ac361c317f4 From Figure window tab pop-up menu, spectrum, spectrogram; remembers the floating figure window position when docked and the next detach sends the fig window to the last known position
================================
2026-10-01 0.9.9.b auxe 2.6.1 console: run '#' lines as OS shell commands;
================================
2026-09-13 auxe 2.5.2 bug fix wave() UpdateBuffer buffer overflow crashing
================================
2026-09-09 version 0.9.9 comes with auxe 2.4.1; class definition and management of auxe being reviewed and revised. 
================================
2026-09-04 version 0.9.9 
================================
2026-09-04 Object list view Table viewing improved: Use a different color gray for top row or left column; display up to "Display Limit"; remembers the last position and size so close and open it again at the last position; top row or left-most column pinned
================================
2026-09-04 Fix randperm bug. auxe 2.4.1
================================
2026-09-04 External module import 
================================
2026-09-03 Audio object list view, column settigs flexible
================================
2026-09-03 Current time display while play audio
================================
2026-09-02 filename embedding using mouse in the main window
================================
2026-09-02 Object UNDO/REDO
================================
2026-09-01 graph docking; range selection extending to L/R, Using L R arrow keys
================================
2026-08-25 figure rendering speed improved
================================
2026-08-24 figure margin reduced
================================
2026-08-23 // F long-filename
================================
2026-08-22 figure(x).selrange
================================
2026-07-28
zero arg function now accepts syntax func() 
================================
2026-07-29 13:17
Allowed no-argument functions to use empty parentheses, e.g. `getfs()`; the historical shorthand `getfs` still works.
================================
2026-07-29 17:01
Added graphics handle `selrange` support for reading, setting, clearing, and copying selected graph ranges; documented named-figure `selrange` and named-plot `.?sel` access to selected data.
================================
2026-07-29 19:52
Preserved audio slicing behavior for the selected-range shortcut so playback/export paths continue to use the intended selected region.
================================
2026-07-29 19:53
Avoided copying signal data during audio checks by using facade-side accessors for lighter validation.
================================
2026-07-29 19:59
Fixed selected-range tail slices to use the range end correctly when the selection extends to the end of the signal.
================================
2026-07-29 20:12
Fixed detection of selected ranges that end at the final sample.
================================
2026-08-23 16:55
Added a quote-free `//` shorthand syntax to the console: a line starting with `//` is preprocessed into a fully-quoted assignment before it reaches the engine, so string arguments (e.g. file paths) no longer need manual quoting. (0.9.7)
================================
2026-08-24 23:13
Improved figure(x) graphics: reduced figure window margins, skipped RMS computation on a figure's first audio load, and eliminated redundant SignalData copies through the figure(x) display pipeline (existence checks no longer materialize the full signal, and SignalGraphWindow now shares a SignalDataPtr instead of deep-copying the signal at each step) — cutting the copy/allocation overhead for large stereo signals from ~5 full copies down to ~2. (0.9.7.1)
================================
2026-08-25 00:15
Sped up wave()/plot() for large signals: getSignalData() now caches the built SignalData per object instead of rebuilding it (full copy + RMS scan) every time reconcileScopedWindows() runs after any console command; buildSignalDataFromAuxObj() moves the sample buffer straight in for the common single-segment case instead of zero-filling then copying; and GraphicsFigureModel::syncLineData() skips the gap-fill pass when there are no gaps and bulk-copies instead of pushing samples one at a time. (Considered also folding the WAV int->float->double conversion into a single pass, but benchmarking showed it was a net loss — the wider intermediate buffer added more memory traffic than the removed pass saved — so that part was not applied.) (0.9.7.2)
================================
