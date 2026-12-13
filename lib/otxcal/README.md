# otxcal: online TX DC calibration

A zero-IF transmitter leaks its LO, and the leak is cancelled by a constant pair `d` that the
transmitter adds to every sample. otxcal finds that pair from the bursts that the radio sends
anyway. The receiver of the same transceiver hears each observed burst through an RF loop-back,
with its LO a little away from the TX LO. One least squares fit per burst then gives the residual
carrier `r = c + d` that is left on the air, and a tracker moves the pair against it.

The folder is self-contained. It is plain C99 with `float` only, and it needs no `malloc()`, no
file, no clock and no other header than the C library. It builds for a Cortex-M33 with FPv5-SP without a double
helper. Copy the folder into another project, or use it from CMake:

```cmake
add_subdirectory(otxcal)             # target otxcal, include otxcal.h
target_link_libraries(myradio PRIVATE otxcal)
```

`cmake -S lib/otxcal -B build-otxcal -G Ninja && ninja -C build-otxcal && ctest --test-dir
build-otxcal`, run from the root of the FART tree, builds it alone in a directory of its own and
runs its tests.

## Model

The RX samples are rotated back by the LO distance (`z`) and aligned with the TX samples `x` as
they went to the radio, with the pair `d` in force. One burst is then fitted with

    z[n] = sum_k p_k s[n-k] + sum_k q_k conj(s[n-k]) + a + e rot^n,    s = x - d

with three taps `k = -1, 0, 1`. In this model `G = sum p_k` is the loop gain and `r = a / G` the
residual in TX full scale. The term `q / G` is the TX IQ image, and `e` is the DC of the receiver,
which the rotation turns into a tone. The RX LO must be away from the TX LO, because on the same
LO the RX DC and the TX leak are one constant and the fit is singular. The regression runs on
`s = x - d` instead of `x`, which keeps the constant small, so single precision gives the same
residual as double to better than -130 dBFS (test `precision`).

`OTX_TAPS` (1 or 3, default 3) is a compile time constant. One tap was 3 dB off in the residual
on recorded bursts of a LinHT, because the delay of the loop has a fraction.

## API

```c
struct otx_config c = {
    .rot = { cosf(w), sinf(w) },     /* w = 2 pi lo_hz / fs: the burst at -lo_hz */
    .lag_min = 448, .lag_max = 832,  /* RX index of TX[0]                          */
    .corr_len = 256, .skip = 0, .n_max = 4096,
};
struct otx_track_config tc;
struct otx_track track = { 0 };      /* NONE; a stored pair in .pair is a seed  */
struct otx_job job;
struct otx_result res;

otx_track_config_default(&tc);
otx_track_boot(&track, track.pair);  /* before the first burst of the level     */
/* ... a burst goes out with `pair`, its RX samples from RX index lag_min on: */
otx_job_begin(&job, &c, pair, tx, ntx, rx, nrx);
while (otx_job_step(&job, 16, 512, &res))  /* 16 lags or 512 samples per call */
    ;                                      /* (spread it over calls)            */
switch (otx_track(&track, &tc, &res, rx_pll_locked, &pair)) {
case 0: /* new pair: use it from the next burst on */ break;
case 1: /* rejected: the pair stays */ break;
case 2: /* no usable pair: bootstrap again, with `pair` as the seed */ break;
case 3: /* bootstrap: send its next shot with `pair` */ break;
}
```

| Function | What |
|---|---|
| `otx_job_begin()`, `otx_job_step()` | delay search and estimate of one burst in slices; the library keeps no samples, only the normal equations (sums of blocks of 256 samples, then the totals) |
| `otx_delay_*()`, `otx_begin()`, `otx_push()`, `otx_end()` | the parts of the job: the integer delay (normalised correlation of `corr_len` TX samples with the rotated RX samples over the lag window, both without their mean) and the estimate |
| `otx_sensor_mean()` | mean and standard deviation of the die temperature sensor of the SX1255 on Q: the second half of the samples with \|Q\| of at least `OTX_SENSOR_MIN`, no lag needed |
| `otx_track_boot()`, `otx_track()` | the pair of one level and radio state |

The estimate reports the residual, the loop gain, the EVM, the largest RX sample and the number
of samples used. It flags only what makes these numbers unusable, which is a singular system or a
correlation peak on the edge of the window. A wrong lag inside the window gives a fit that the EVM
gate rejects, so the delay search needs no second criterion. The gates themselves are in the
tracker, and a result passes them when all of these hold:

- at least `n_min` samples,
- the largest RX sample below `clip`,
- the EVM (residual power over the power of the fitted signal) at most `evm_max`,
- `|G|` between `gain_min` and `gain_max`,
- the RX PLL locked by the word of the caller.

## Tracker

| State | Entered | Step | Observed |
|---|---|---|---|
| NONE | start (a stored pair is only the seed), or after a failure below | | no burst may go out |
| BOOT | `otx_track_boot()`: `boot_shots` known bursts with the PA off (8) | see below | those bursts |
| CONVERGE | after BOOT | `k r`, at most 0.05 | every burst |
| TRACK | after `conv_n` (16) results | `k r`, at most 0.05 | every Nth (the caller) |

A bootstrap consists of `boot_shots` bursts. The first one is sent with the seed and moves the
pair by its whole residual, and `otx_track()` answers 3. The others are sent with that pair, and
the last of them moves it by the mean of their residuals. More than one shot is needed because an
estimate errs in proportion to the residual it sees, for example through a loop gain off by a
fraction or through the phase of `G`. On the bootstraps of two LinHT Rev C at 50 mW the pair of
one burst was 1.2 % of the leak away from the tracked pair at random and 1.5 % by bias, which
leaves -35 dBFS of a leak of 0.9. The later shots see only the residual of the first, so that error shrinks with
it. Their mean also takes the noise down by the number of shots. With these numbers the test
`test_boot_shots()` gives -35 dBFS for one shot and -59 dBFS for eight. A shot that fails a gate
starts the bootstrap again from the seed. After `rejects_max` such shots in a row the seed becomes
0, because a stored seed that no longer fits the radio (another antenna, or a pair too large for
the DAC at a higher `tx_level`) would otherwise spoil every shot, and a bootstrap from 0 only takes
the whole leak in its first shot.

After the bootstrap every accepted result is an estimate `d - r` of the pair, and the tracker
keeps their mean. The step is `k r` with `k = 1 / (used + 1)` (1, 1/2, 1/3, ...), and `k_min`
once that is smaller. The first result after the bootstrap is also the first one with the PA on,
so it replaces the pair of the bootstrap, which is about 1 % off for the PA. With `k_min` the
mean becomes an exponential one over about `2 / k_min` results. One estimate on a LinHT at 50 mW
scattered by about -44 dBFS (residuals of -40 to -50 dBFS per burst of a converged pair). A
pair moved with `k` scatters by that times `sqrt(k / (2 - k))`, so `k` = 0.5 gave the jitter of
0.005 seen on the unit and `k_min` = 1/32 puts the pair at about -62 dBFS (test
`test_track_noise()`). A smaller `k_min` is quieter but slower, because a drift of `rho` per
observation leaves `rho / k_min` of residual and the leak drifts while the PA warms up. With two
LinHT on a cable a `k_min` of 1/256 kept the residual on one side for ten minutes, and the peer
measured the carrier at -41 to -61 dBFS. With 1/32 it measured -48 to -61 dBFS, and the pair
follows a drift with a time constant of 32 observed bursts.

A result is rejected when a gate failed or when the new pair would be larger than `pair_max`.
After `rejects_max` (8) rejects in a row `otx_track()` answers 2 (bootstrap again), and the current
pair becomes the seed. It also answers 2 when a pair in TRACK would leave the circle of `bound`
(0.05) around the pair at the start of TRACK, or a pair in CONVERGE the circle of `conv_bound` (0.1)
around the pair of the bootstrap, and then that pair is the seed. These two bounds, and not
`pair_max`, limit what a biased observation path can do to the carrier, because the raw leak of a
LinHT at 50 mW is near full scale (0.9 to 0.97 in the bootstraps of two Rev C) and `pair_max`
(1.0) must allow it. The bound of CONVERGE is wider because the bootstrap runs with the PA off and misses
the part of the leak that the PA adds, so the first bursts after a bootstrap carried up to 0.04 of
full scale at the peer. The numbers in brackets are the defaults of `otx_track_config_default()`.

## Tests

`tests/synth.c` makes synthetic bursts in C from a band-limited signal, the pair, a TX IQ image,
the leak, a loop gain with a fractional delay, a key lead and tail, an RX image, RX DC and noise.
`tests/test_otxcal.c` compares the estimates on these bursts with the true values, and it covers:

- every lag of the window and half a sample,
- a missing burst, a clipped one, another station on top and a gain out of range,
- the input cut into pieces of any size, which gives the same bits as the job,
- float against a double build of the same source (`otx_double.c`) for 256 to 250 000 samples
  and pairs up to 0.95,
- the tracker on made-up results, on estimates with noise and in a loop with a drifting leak,
- two vectors of the numpy reference model that the estimator was developed against (13 taps
  per regressor and a frequency error, `tests/vectors/`), with its estimate and the true values.
  The model itself is not part of this tree.
