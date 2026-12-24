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
