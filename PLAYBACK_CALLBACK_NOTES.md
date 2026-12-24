# Playback callbacks and graph behavior

The graph's Space key plays the selection or visible range. F4 shows an FFT of
that same range. Keep those controls independent of scripted playback.

The earlier Toccata preview used a separate Qt capture helper with a custom
graph renderer. It is outside this repository. The renderer is absent from
this baseline. Reopen the built app after rebuilding to test the baseline.

A progblocks callback is scheduled by asynchronous polling. In a test with
47,867 samples at 8 kHz, the handle passed to that callback kept its initial
progress while the workspace handle advanced. Use the playback device's
processed frame count for playback events. Keep the signal analysis, axes
layout and selection in an opt-in AUX example. Keep Qt work on the GUI thread.

Regression checks should cover ordinary play, graph Space and F4, pause,
resume, stop, completion, callback errors and two independent sessions.

## Opt-in playback in auxlab2

Use `ph = play(x, 33, "callback_name", user)` for buffered mono or stereo
audio. The fourth argument is optional. A string in argument three selects
the callback form. Numeric repeat counts and queueing on ordinary handles
retain their existing dispatch. The backend preserves the app's single
buffered playback policy. Starting another playback replaces the current one.
Callback handles do not support queueing.

The engine resolves the UDF and supplies per-session state through the
optional playback backend hook. The existing install overloads remain
available. MainWindow defers setup until the console has bound the result,
then starts the sink. A GUI timer samples processedUSecs. The interval is
a scheduling request. Delayed ticks combine frames without dropping audio.
Pause suspends the timer and sink. Resume continues from the previous frame.
Normal completion delivers any remainder with in.done set. Explicit stop,
replacement and errors cancel the callback. No UDF runs on an audio thread.

The setup event includes the full interleaved playback timeline converted
from 16-bit PCM to AUX audio. This costs memory proportional to the signal
length. Later events carry only newly played samples. Use in.position and
in.?fs for timing. Reading the queue depth can lead the device.

The callback returns persistent outputs. For direct graphics handle outputs
the app applies normalized axes pos, xlim, ylim and selrange, and line xdata,
ydata, normalized RGB color and drawallsamples. Setting the last flag to 1
uses a connected, clipped trace for dense data. Its default is off. The
example owns the layout, analysis window, Hann weighting, FFT and dB scale.

## Reproduction

Make both files under examples/playback available in the AUX search path.
With the local toccata.aux available, run these commands in the console.

```aux
[x,y]=toccata(200,180,.6);
ph=animate_play(x,100);
```

At 8 kHz, the lower left plot should show 800 samples in seconds. The lower
right plot should peak near 0.4, 0.6 and 0.8 kHz on the first sustained note.
The overview selection follows the last 100 ms. The first window is padded
on the left. The last second of this example is silent.

- During playback run `pause(ph)` and verify ph.frames stops changing.
  Run `resume(ph)` and verify continued motion. At natural completion expect
  ph.frames equal to length(x), ph.prog equal to 100 and ph.active equal to 0.
- Start `q=animate_play(x,50)`. Check `length(q.tail)` is 400 at 8 kHz.
  Run `stop(q)` and verify the session is inactive.
- Try a callback raising an error after setup and check the console and
  inactive handle. Then play a normal signal and verify no callback fires.
- In the Audio Objects list select x and press Enter. F4 and Space should
  show the original inset FFT and playhead with no additional axes.

Engine regression coverage lives in test/regression_record_callback.cpp.
The desktop demo requires the matching aux_engine build. MP4 capture remains
external to the app.
