# B1: Timers double each time they fire

- **Status:** Fix available
- **Severity:** high
- **Affected versions:** 0.1.0 to 0.4.1 (weather since 0.2.0, agents since 0.2.1)
- **Fixed in:** 0.4.2
- **Reported:** 2026-12-29, by Fred: three dock programs filled most of a
  processor core on a slow laptop

## What happens

`tam-weather` and `tam-tides` use a whole processor core from about 20 minutes
after their panel was first opened, also when it is closed again.
`tam-agents` does so some hours after the dock starts, without a panel. Their
memory grows to about 60 MB.

## What should happen

At rest nothing runs.

## Steps to reproduce

Open the weather panel, close it, and wait half an hour. `top` shows
`tam-weather`.

## Cause

    minute_timer = MAX(0, tam_loop_timer(...));

`MAX` was a macro that evaluated its larger argument twice, so this started two
timers and kept the number of one. The other could not be cancelled, and
started two more when it fired: twice as many each minute, or each 15 minutes
in `tam-agents`. The loop looks through all its timers for each one that fires.

## Fix and verification

`applet_timer_set` (`src/applet.h`) keeps one timer for each variable. `MIN`,
`MAX` and `CLAMP` evaluate their arguments once.

`tests/count-timers.h` counts the timers that tides, weather and agents start.
Those checks failed on 0.4.1 and pass on 0.4.2. Not yet checked in a build
Fred runs.
