# Live waveform and spectrum

Put both AUX files on the UDF search path or use `#cd` to enter this folder
after loading a mono audio signal into `x`. Run in the auxlab2 console.

```aux
ph = animate_play(x,100);
```

The window length is in milliseconds and defaults to 100. The overview
highlights the most recent window. The detail plots use seconds and kHz,
with spectral amplitude in dBFS. Use `pause(ph)`, `resume(ph)` and `stop(ph)`
while it plays. The last frame remains visible after playback.

[animate_play.aux](animate_play.aux) starts playback. [animate_frame.aux](animate_frame.aux)
is the callback. Edit it to customize the display. See the
[developer notes](../../PLAYBACK_CALLBACK_NOTES.md) for the backend contract.
