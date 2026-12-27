# Offline acoustic echo cancellation in auxlab2

This example processes a complete, predefined mono recording. It needs no audio
device, microphone permission, callback, or streaming backend. The UDFs use
ordinary AUX vector arithmetic, indexing, `filt`, and audio conversion.

## Run in auxlab2

For a quick demonstration, choose **Settings > View Runtime Settings**, set
**Sampling Rate** to **8000**, and accept the dialog. The UDF also works at the
current rate without changing settings, but higher rates require more samples and
more filter taps. Run these commands in the console:

```aux
#cd /Users/bkwon/dev/auxlab2/examples/aec
r = aec_demo(60);
d = r.d;
e = r.e;
s = r.s;
plot(d)
plot(e)
plot(s)
```

The three signals plotted above are:

- **`d` — Microphone input (mic capture):** The signal captured by the
  microphone, containing both the acoustic echo of the far-end reference and
  the near-end signal. This is the microphone input to the echo canceller.
- **`e` — Echo-cancelled output (residual error):** The microphone signal after
  subtracting the estimated echo. This is the error signal used by the NLMS
  algorithm to adapt the filter coefficients when adaptation is enabled.
- **`s` — Near-end signal (target signal):** The original near-end signal
  without acoustic echo. This is the signal we aim to recover through echo
  cancellation. It is known in this simulation but is not directly available
  to the echo canceller in a real-world application.

The objective of acoustic echo cancellation is to make `e` as close to `s`
as possible, not necessarily to minimize the energy of `e`. Ideally,
$e(n) = s(n)$, so the output approaches silence only when the near-end signal
is absent. Comparing these three signals visually or audibly demonstrates how
effectively the algorithm removes the acoustic echo while preserving the
near-end signal.

Each `plot` opens a graph. Alternatively, select a signal in Audio Objects and
press Enter. Zoom into the double-talk intervals to compare `e` and `s`.
Optional playback is `play(d)` followed separately by `play(e)`; the
identification probe sounds like noise. Playback is not part of the algorithm.

Open `aec_nlms.aux` with **File > Open UDF...**, put a breakpoint on the echo
estimate or coefficient update, and run the demo again to inspect `u`, `w`,
`ref_energy`, `e(n)`, `alpha`, and `delta_w`. Use a shorter `aec_demo(10)` while debugging. See the
repository tutorial for stepping and continuing.

## What is being emulated?

```text
reference x -----> simulated room FIR h ----> echo ----+
     |                                               +--> microphone d
     |                          near-end signal s ---+
     v
adaptive FIR w --> estimated echo y
                                  microphone d - y --> residual e
```

### Signal model and notation

We use conventional adaptive-filter notation throughout the mathematical
explanation and the AUX implementation below. All signals and
coefficients are real-valued in this example.

| Symbol / AUX name | Meaning |
| --- | --- |
| $x(n)$ / `x(n)` | Far-end reference sample |
| $d(n)$ / `d(n)` | Microphone sample (desired response in adaptive-filter terminology) |
| $s(n)$ / `s(n)` | Near-end signal, known only to the simulator |
| $\mathbf h$ / `h1`, `h2` | True room impulse response (two simulated paths) |
| $\mathbf u(n)$ / `u` | Reference delay-line vector, length $M$ |
| $\mathbf w(n)$ / `w` | Adaptive FIR coefficient vector before the update |
| $y(n)$ / `y(n)` | Estimated echo |
| $e(n)$ / `e(n)` | Residual error; also the echo-cancelled output |
| $E_u(n)$ / `ref_energy` | Sum of squared samples in the reference delay line |
| $a(n)$ / `adapt(n)` | Binary adaptation-enable mask |
| $\mu$ / `mu` | Dimensionless NLMS step size |
| $\alpha(n)$ / `alpha` | Scalar update multiplier |
| $\Delta\mathbf w(n)$ / `delta_w` | Coefficient increment vector, length $M$ |
| $\epsilon$ / `epsilon` | Positive denominator regularization constant |
| $E_{\min}$ / `min_energy` | Minimum reference energy required for adaptation |

The simulated microphone signal is `d = filt(x, h) + s`. For a room response
represented by $M$ taps, define the reference delay line as

$$
\mathbf u(n) = [x(n), x(n-1), \ldots, x(n-M+1)]^T.
$$

The microphone signal, estimated echo and residual error are

$$
\begin{aligned}
d(n) &= \mathbf h^T\mathbf u(n)+s(n), \\
y(n) &= \mathbf w^T(n)\mathbf u(n), \\
e(n) &= d(n)-y(n) \\
     &= (\mathbf h-\mathbf w(n))^T\mathbf u(n)+s(n).
\end{aligned}
$$

The canceller receives only $x$, $d$, and the adaptation mask. It does not
receive $\mathbf h$, the true echo, or $s$. With sufficient excitation, a
representable stationary echo path and echo-only adaptation, the goal is
$\mathbf w(n)\to\mathbf h$, so that $e(n)\to s(n)$. Here the term *desired
response* refers to the adaptive filter's training target $d$, not the desired
near-end audio $s$.

### NLMS implementation in AUX

The following is the sample-loop algorithm in `aec_nlms.aux`.

```aux
epsilon = 1e-8;
min_energy = 1e-10;
```

Initialize these constants before the sample loop. At sample `n`:

```aux
u = [x(n) u(1:M-1)]
y(n) = sum(w * u)
e(n) = d(n) - y(n)
ref_energy = sum(u * u)
if adapt(n) > .5 && ref_energy > min_energy
    alpha = mu * e(n) / (ref_energy + epsilon)
    delta_w = alpha * u
    w += delta_w
end
```

In AUX, `*` is elementwise multiplication for vectors; `sum(w * u)` is the dot
product. Each iteration shifts the reference delay line, estimates the echo
using the current coefficients, subtracts the estimate from the microphone,
computes reference energy, and conditionally updates the coefficient vector.
The current output `e(n)` is calculated **before** the coefficient update.

The reference energy is the squared Euclidean norm of the delay line, not the
energy of the microphone or the entire recording:

$$
E_u(n)=\|\mathbf u(n)\|^2=\sum_{k=0}^{M-1}x^2(n-k).
$$

At 8 kHz with 256 taps, this is the sum of squares over a 32 ms window.
The NLMS coefficient update, when enabled, is

$$
\boxed{\mathbf w(n+1)=\mathbf w(n)+
\frac{\mu e(n)}{\|\mathbf u(n)\|^2+\epsilon}\mathbf u(n)}.
$$

### Vector dimensions and time indexing

The sample index $n$ and tap index $k$ are independent. At every sample,
$\mathbf w(n)=[w_0(n),\ldots,w_{M-1}(n)]^T$ is the entire FIR coefficient
vector, not a scalar. The UDF stores only the current vector `w` (length $M$).
The dot product `sum(w * u)` produces a scalar echo estimate, whereas the
update multiplies the reference vector by a scalar:

$$
\alpha(n)=\frac{\mu e(n)}{E_u(n)+\epsilon},\qquad
\Delta\mathbf w(n)=\alpha(n)\mathbf u(n).
$$

| AUX expression | Dimension |
| --- | --- |
| `mu`, `e(n)`, `ref_energy`, `epsilon`, `alpha` | Scalar |
| `u`, `w`, `delta_w` | Vector of length $M$ |
| `sum(w * u)` | Scalar |

Equivalently, for each individual tap $k=0,\ldots,M-1$ (AUX indices 1 through $M$),

$$
w_k(n+1)=w_k(n)+
\frac{\mu e(n)x(n-k)}{\sum_{i=0}^{M-1}x^2(n-i)+\epsilon}.
$$

The full conditional update is

$$
\mathbf w(n+1)=
\begin{cases}
\mathbf w(n)+\alpha(n)\mathbf u(n), & a(n)>0.5\ \text{and}\ E_u(n)>E_{\min},\\
\mathbf w(n), & \text{otherwise}.
\end{cases}
$$

At the beginning of iteration $n$, `w` holds $\mathbf w(n)$. After the
conditional update it holds $\mathbf w(n+1)$, even if its contents have not
changed. During a frozen interval the coefficient vector retains the last
successful update, but the delay line `u` advances at every sample and echo
estimation and subtraction continue. When adaptation resumes, the retained
coefficients are updated using the current reference vector and error.
`alpha` and `delta_w` are computed only when adaptation is enabled; their
previous debugger values, if any, are not used during a frozen iteration.

### Why normalize by reference energy?

For the instantaneous squared-error cost $J(n)=\tfrac12 e^2(n)$, the gradient is

$$
\nabla_{\mathbf w}J(n)=-e(n)\mathbf u(n).
$$

Conventional LMS uses a fixed gradient step $\eta$:

$$
\Delta\mathbf w_{\mathrm{LMS}}=\eta e(n)\mathbf u(n).
$$

NLMS instead uses a reference-energy-dependent step:

$$
\Delta\mathbf w_{\mathrm{NLMS}}=
\frac{\mu e(n)\mathbf u(n)}{E_u(n)+\epsilon}.
$$

Suppose the reference amplitude is multiplied by a nonzero factor $c$ during
echo-only adaptation, with the same coefficient mismatch and no independent
microphone noise. Then $\mathbf u'=c\mathbf u$, $e'=ce$, and $E_u'=c^2E_u$.
The LMS update scales by $c^2$, whereas the NLMS update becomes

$$
\Delta\mathbf w'_{\mathrm{NLMS}}=
\frac{\mu c^2 e\mathbf u}{c^2E_u+\epsilon}
\approx\frac{\mu e\mathbf u}{E_u}.
$$

When the reference energy is large compared with $\epsilon$ and adaptation is
enabled, the amplitude factor cancels. A tenfold increase in reference
amplitude would make the conventional LMS update 100 times larger, but leave
the NLMS update approximately unchanged. This is what *normalizing adaptation
by reference energy* means. It does not eliminate the dependence of convergence
on reference spectral content or correlation; a broadband probe is particularly
favorable for identifying the echo path.

### Interpreting the step size

Consider the hypothetical residual obtained by recalculating the output for the
same input vector after the update (not the next sample's actual residual):

$$
\begin{aligned}
e_{\mathrm{post}}(n)&=d(n)-\mathbf w^T(n+1)\mathbf u(n)\\
&=\left(1-\mu\frac{E_u(n)}{E_u(n)+\epsilon}\right)e(n).
\end{aligned}
$$

Ignoring regularization for nonzero reference energy gives
$e_{\mathrm{post}}(n)=(1-\mu)e(n)$. Thus:

| $\mu$ | Interpretation (unregularized, update enabled) |
| --- | --- |
| 0 | No adaptation |
| 0.5 | Correct half of the instantaneous error (demo setting) |
| 1 | Eliminate the instantaneous error for this input vector |
| 1.5 | Overshoot, leaving half the error magnitude with reversed sign |
| 2 | Reverse the error without reducing its magnitude |

The condition $|1-\mu|<1$ explains the conventional NLMS range $0<\mu<2$,
which the UDF requires. It describes instantaneous error contraction, not a
guarantee of convergence for arbitrary inputs or noise. In geometric terms,
with $\mu=1$ and no regularization, NLMS makes the minimum-norm coefficient
change that satisfies the current sample's constraint
$\mathbf w^T\mathbf u(n)=d(n)$. Multiple sufficiently informative input
vectors are needed to identify the full impulse response.

### Adaptation control and numerical protection

`adapt` is a binary vector aligned sample-by-sample with `x` and `d`. A value
of 1 permits coefficient updates, while 0 freezes the coefficients. The
comparison `adapt(n) > .5` treats the numeric mask as a Boolean flag.

During double talk, the residual contains near-end speech. Even when
$\mathbf w=\mathbf h$, the residual is $e(n)=s(n)$, and an enabled NLMS update
would perturb the correctly identified coefficients by

$$
\Delta\mathbf w=\frac{\mu s(n)\mathbf u(n)}{E_u(n)+\epsilon}.
$$

The simulation avoids this by setting `adapt` to zero during known near-end
activity. This is an oracle mask, not a double-talk detector. A practical AEC
needs a detector or a robust learning-rate controller.

The other two protections are distinct:

- `min_energy = 1e-10`: disable adaptation altogether when the delay-line
  reference energy is too small to provide useful excitation.
- `epsilon = 1e-8`: prevent division by zero and limit excessive adaptation
  at low reference energy. The effective instantaneous correction fraction is
  $\mu E_u/(E_u+\epsilon)$ when adaptation is enabled.

Both constants depend on the signal amplitude scale. Neither the adaptation
mask nor the energy threshold disables echo estimation or subtraction; they
only freeze the coefficient update.

### Simulation schedule and chunking

`aec_demo` generates a deterministic broadband probe once, constructs the entire
microphone signal, and then processes it in 100 ms chunks. Both `state.w` and
`state.u` survive chunk boundaries. Chunking emulates sequential processing of a
long recording; it does not make a sample loop faster or make this a real-time
implementation. This demo keeps the complete input and output arrays in memory.

For the 60-second example:

| Time | Scenario | Expected output |
| --- | --- | --- |
| 0–15 s | Far-end reference and echo only | Initial convergence, then nearly silence |
| 15–25.2 s | Near-end signal and echo together | Near-end signal preserved |
| 25.2–34.8 s | Echo only | Nearly silence |
| About 34.8 s | Room impulse response changes | Temporary residual echo, then re-convergence |
| 45–49.8 s | Second double-talk interval | Near-end signal preserved |
| Remainder | Echo only | Nearly silence |

The double-talk mask is an **oracle** derived from the known simulation schedule.
Adaptation freezes during those intervals, but echo subtraction continues. A real
AEC needs a double-talk detector or a robust learning-rate controller.

## Inspect the results

The demo returns audio fields `r.x`, `r.d`, `r.s`, `r.y`, `r.e`, and
`r.echo` (true simulated echo). `r.w` is the final adaptive coefficient
vector and `r.h_final` is the final true room response. The progressive
result exposes `r.e`, `r.y`, and `r.state.w`.

```aux
r.erle_db
r.erle_valid
r.w
r.h_final
```

`erle_db(b)` is echo return loss enhancement for the one-second window ending at
second `b`: `10*log10(echo_energy / residual_energy)`, with a numerical floor.
In echo-only windows, this corresponds to

$$
\mathrm{ERLE}=10\log_{10}\frac{\sum_n(\mathbf h^T\mathbf u(n))^2}{\sum_n e^2(n)}\ \mathrm{dB},
$$

where the sums are over the measurement window (with numerical flooring in the
implementation). Only entries where `erle_valid(b) == 1` are measurements. Other entries are zero
placeholders for windows containing near-end activity; do not interpret those
zeros as failed cancellation. With real recordings, true echo is usually unknown,
so use microphone/output power only during independently identified echo-only
intervals. During double talk, a quiet output alone is not evidence of success:
compare the residual output $e$ with the known near-end signal $s$ in this simulation.

Previously reported local verification with the app's built engine at 8 kHz,
60 seconds (before the notation-only refactor; not rerun here):

- 480,000 samples, 256 adaptive taps, 600 chunks.
- First-second ERLE about 15.8 dB; second-second ERLE about 132.7 dB.
- Peak $e-s$ error (`r.e - r.s`) in seconds 20–24: approximately `2.735e-8`.
- Maximum final coefficient error relative to the second room: `6.204e-9`.
- Separate short checks: chunked versus whole output and coefficient differences
  were exactly zero; frozen coefficients and silent-reference pass-through also
  had zero error.

The huge settled ERLE is a consequence of matching finite, linear FIR paths and
no microphone noise. It is not a real-world performance claim. The near-end signal
is a synthetic two-tone stand-in, not recorded speech. This is a transparent
algorithm/debugging example, not a perceptual speech benchmark.

## Use your own long recording

Load two aligned mono recordings at the same sampling rate: `referenceAudio` is
the signal sent to the loudspeaker; `micAudio` contains its echo plus near-end
speech. Convert them to vectors before calling the UDF. Initialize once:

```aux
x = vector(referenceAudio);
d = vector(micAudio);
state.w = zeros(256);
state.u = zeros(256);
adapt = ones(length(x));
[e, y, state] = aec_nlms(x, d, adapt, state, .5);
residualAudio = audio(e);
```

The all-ones mask above assumes echo-only training. Set mask samples to zero
during known near-end speech, or supply a separately implemented detector.
For long files, use the chunk loop in `aec_demo.aux` and initialize state before
the loop. `audio(e)` uses the runtime sampling rate, which must match the files;
perform any required resampling/alignment first. Keep the common amplitude scale
of reference and microphone; avoid independently normalizing each chunk.

At 8 kHz, 256 taps cover 32 ms including propagation and device delay. The demo
uses reflections at 6–27 ms, not a long reverberant room. Increase the tap count
to cover the actual delay and room tail, or compensate a known bulk delay before
adaptation. Longer recordings need more processing time and memory, not more taps.
Longer echo paths need more taps. This interpreted time-domain implementation
costs O(samples × taps); frequency-domain block adaptation is a better next step
for long impulse responses. Clipping, nonlinear loudspeakers, clock drift, robust
double-talk handling, and residual-echo suppression are outside this example.

Background: [MathWorks acoustic echo cancellation example](https://www.mathworks.com/help/audio/ug/acoustic-echo-cancellation-aec.html)
describes the same reference/microphone/near-end arrangement and adaptation control.


## Progressive processing

With progressive mode available in the engine, set the runtime sampling rate to
8000 and run these commands from this directory:

```aux
setup = aec_setup(10);
r <- progblocks(setup.x, 100, "aec_progress_block", setup.d, setup.adapt, setup.taps, .5)
r.h.status
r.h.samples_completed
r.samples
```

`aec_setup` prepares the same predefined signals as `aec_demo` without running
NLMS. The reducer calls `aec_progress_block` on successive 100 ms blocks and
publishes the accumulated result between batches. `r.e` and `r.y`
are audio objects containing the completed prefix, and `r.state.w` and `r.state.u`
carry the adaptive filter across blocks. Inspect `r.h.error` if the status is
`error`. Once at least one block has completed, plot the growing clean output:

```aux
plot(r.h.completed)
```

`r.h.completed` also contains the completed clean audio. The number of samples
processed is `r.h.samples_completed`.

After the first block is available, play the growing clean output directly:

```aux
p = play(r.h.completed)
p.underflow_count
stop(p)
```

Playback follows new blocks until processing and playback finish. If playback
catches the producer, it inserts silence and resumes at the first unplayed
sample. `p.underflow_count` counts interruptions; `p.underflow_duration` is in
milliseconds. Assigning `e = r.h.completed` creates a snapshot, so pass
`r.h.completed` directly to `play` for continuous playback. The plot likewise
follows `r.h.completed` when used directly; plotting the `e` snapshot does
not. The callback runs on the evaluator thread one block
at a time, and this interpreted NLMS
remains computationally expensive, particularly at 48 kHz. Start with 10 seconds
at 8 kHz. The known adaptation mask is aligned with the reference and microphone;
it is still an oracle, not a double-talk detector.
