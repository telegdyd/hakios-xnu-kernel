# Thermal limiter

The phone heats up: before graphics were removed, a GPU sensor read 69.1 °C (`darwin26-boot.md`, item 14), and
`cpufreq=1` runs every core group at its top row with nothing holding it back. The kernel side is
`drivers/board/thermal.c` (the arithmetic is in
`board/thermal_core.h`). It is device-independent: the sensor and frequency controller addresses come
from the board's files.

## What it does

Once a second (`th_period_ms`), it reads every sensor of both TSENS controllers that has a reading. It never
writes to them, and it ignores implausible readings (below −40 °C or above 150 °C). Then, from the hottest reading:

| Hottest | Processors (each EPSS group's frequency row) | Panel |
| --- | --- | --- |
| ≥ `th_trip` (70.0 °C) | one row lower each second, down to the group's floor (1.0 GHz for the small cores, 1.1 GHz for the big ones) | capped, linearly down to 60 % |
| between `th_clear` and `th_trip` | stays where it is (hysteresis) | stays |
| ≤ `th_clear` (62.0 °C) | one row back each second | the cap rises with it |
| ≥ `th_critical` (95.0 °C) | the floor at once | 60 % |
| no reading at all | stays where it is: not knowing how hot it is is no reason to give rows back to a phone held back because it was hot | stays |
| a sensor that had readings silent, the others cool | nothing given back (held further if another is hot) until it answers again: the silent one may be the hot one | stays |

The limiter never raises a group above the row it found at start: without `cpufreq=1` the groups stay at their
300 MHz and it never writes. At the end of the run the rows are restored, so the loader is not left slow.

The panel's cap goes to `hakios_backlight_set_cap()` (`Documentation/backlight.md`, `hw.backlight.cap`): an AMOLED
at full white is heat as well, and an iPhone dims when hot. The GPU's speed is not changed here, because it
belongs to its GMU (`adreno_speed`). `hakios_thermal_step()` exposes how far things are held back, for when the
GPU driver wants to follow.

### A limit for the case, and the chip's own limits (`th_case=`)

A chip may be far hotter than a hand may hold: stock kernels hold the processors back from 90 to 110 °C and the GPU from
95 °C, and have a second limit for the case. With `th_case=45 th_case_full=50` the battery's temperature stands for the case:

- everything (processors, GPU, panel) is held back in proportion between 45 and 50 °C of the battery;
- `th_trip`, `th_clear` and `th_critical` can then be the chip's own (the OnePlus 10 Pro: 90, 85 and 105 °C);
- the GPU goes by its own two sensors (one speed less a look from 95 °C, back from 90 °C), and all the way down when
  the chip is at critical;
- while the battery's temperature is not known, the defaults (70, 62, 95 °C) hold, for the GPU as well.

## Boot arguments and sysctl

| Boot argument | Default (`boot26.py`) | |
| --- | --- | --- |
| `thermal=0/1/2` | 0 (1) | off; read and log the hottest sensor every 10 s; hold back |
| `th_trip=`, `th_clear=`, `th_critical=` | 700, 620, 950 | tenths of a degree; must satisfy clear < trip < critical, otherwise the defaults are used |
| `th_period_ms=` | 1000 | 100 to 10000 |

`sysctl hw.thermal`: `hottest` (tenths of a degree), `step`, `most`, and `trip`/`clear`/`critical`, which root can
change while running, for tuning without a new kernel.

## Device data

The driver reads the board's row (`hakios_board()`): `thermal { }` and `cpufreq { }` of the SoC's file, and
`thermal { }` of the board's. For the SM7350 and SM7325 phones so far, whose board files are their
packages on the `devices` branch:
- TSENS `tsens_tm_physical` at 0x0c263000 and 0x0c265000;
- EPSS at 0x18591000, three groups of 0x1000;
- floors 1000/1100/1100 MHz.

`tools/boards.py new --dts` reads the first two from a device tree. A board without `thermal { }` is
told so and nothing is read. Without `cpufreq { }` in its SoC file the limiter only looks.

## Testing

`workbench/run.sh` runs:
- `thermal_test.c`: the arithmetic (sensor word, hottest reading, steps, hysteresis, rows, panel cap).
- `thermal_driver_test.c`: the driver itself, unchanged, against a model of two TSENS controllers and three EPSS
  groups. Scenarios:
  - off by default
  - looking only
  - heating then cooling, row by row, with the panel cap
  - hysteresis
  - critical, with restore at the run's end
  - never raising when `cpufreq` is off
  - silent sensors (all of them, or the hot one alone): nothing given back
  - tuning at run time
  - an unknown board
  - a contradictory policy

The tests run on the host and under qemu-aarch64.

On the phone:
1. `boot26.py` (`thermal=1`): the log gets `thermal: hottest sensor NN.N C` every ten seconds. These are the first
   numbers to compare with Android's readings for the same sensors.
2. `--boot-arg thermal=2`: under load (`cpuload=1000`), `thermal: ... held back N of M` should appear around
   70 °C, and the temperature should level off.
