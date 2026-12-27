# P01: six applets out of the dock

- **Status:** in progress. Tides is built and waits for Fred's trial.
- **Versions:** 0.1.0 to 0.3.x

The design, its reasons and the power budget are in `tam-twig`,
[P15](https://github.com/greenermoose/tam-twig/blob/dev/plans/P15-applets.md).
This plan holds the steps in this repository.

## Steps

1. **0.1.0, tides.** Create the repository, the connection and the panel.
   Done 2026-12-27; Fred tries it next.
2. **0.2.x, weather, agents, then system information.**
3. **0.3.x, calendar, then monitor.** Measure all six together.

## Each applet is accepted when

- its panel looks and works as it did inside the dock, on both edges, from
  Overflow and at a fractional scale
- `tam-twig/tests/applet-contract.lua` passes, so no name changed
- the dock with its applets costs no more at rest than Tamlinux 0.8.12
- it uses less than 3 MB of its own before its panel opens

## Tides, measured

2026-12-27, 45 seconds, three docks of each at the same time, with the same
layout and no requests (`tam-twig/tests/idle-cost.lua`):

    dock                   CPU ms/s        wakeups/s
    0.8.12 (0.4.61)        2.64 to 2.75    7.67 to 7.73
    0.4.66 with tides      2.70 to 2.82    7.73 to 7.98
      tides alone          0.000           0.000

The two docks differ by less than runs of the same dock did on the day the
budget was set (2.61 to 2.93). Tides uses 0.2 to 0.3 MB of its own before
its panel opens and 0.8 MB after. The panel is on screen 10 to 12 ms after
the command, and took 13 to 28 ms inside the dock.
