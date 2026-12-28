# P01: six applets out of the dock

- **Status:** in progress. Fred accepted tides on Tamlinux 0.9.1. Weather,
  agents, system information, the calendar and the monitor are
  built.
- **Versions:** 0.1.0 to 0.3.x

The design, its reasons and the power budget are in `tam-twig`,
[P15](https://github.com/greenermoose/tam-twig/blob/dev/plans/P15-applets.md).
This plan holds the steps in this repository.

## Steps

1. **0.1.0, tides.** Create the repository, the connection and the panel.
   Done 2026-12-27.
2. **0.2.x, weather, agents, then system information.** Weather, with the
   settings messages, is built in 0.2.0, agents in 0.2.1 and system
   information in 0.2.2 (2026-12-28).
3. **0.3.x, calendar, then monitor.** The calendar is built in 0.3.0
   and the monitor in 0.3.1 (2026-12-28). Then measure all six together.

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

## Weather, measured

2026-12-28, 45 seconds, three docks of each at the same time, with the stock
layout and no requests:

    dock                          CPU ms/s        wakeups/s
    0.8.12 (0.4.61)               2.38 to 2.67    7.76 to 7.87
    0.4.70 with tides, weather    2.54 to 2.65    7.71 to 7.87
      weather alone               0.000           0.000

Weather uses 0.2 to 0.3 MB of its own before its panel opens.

## Agents, measured

2026-12-28, 45 seconds, two docks at the same time, three times, with Fred's
layout and no requests:

    dock                            CPU ms/s        wakeups/s
    0.8.12 (0.4.66 installed)       2.34 to 2.65    7.51 to 7.56
    0.4.71 with three applets       2.42 to 2.47    7.49 to 7.56
      agents alone                  0.000           0.000

Agents uses 0.23 MB of its own before its panel opens.

## System information, measured

2026-12-28, 45 seconds, three docks at the same time, three times, with a
layout that holds system information and no requests:

    dock                              CPU ms/s        wakeups/s
    0.8.12 (0.4.61)                   2.53 to 2.57    7.42 to 7.56
    0.4.72 with three applets         2.43 to 2.54    7.47 to 7.56
    0.4.73 with four applets          2.38 to 2.58    7.44 to 7.58
      system information alone        0.000           0.000

System information uses 0.3 MB of its own before its panel opens.

## Calendar, measured

2026-12-28, 45 seconds, two docks at the same time, three times, with the
stock layout and no requests:

    dock                              CPU ms/s        wakeups/s
    0.4.66 installed                  2.83 to 2.95    7.47 to 7.64
    0.4.74 with its applets           2.67 to 2.80    7.51 to 7.56

The calendar is not started until its panel opens, so it uses nothing before
then. After opening it used 0.33 MB of its own.

## All six, measured

2026-12-28, 45 seconds, two docks at the same time, three times, with a
layout that holds all six and no requests:

    dock                              CPU ms/s        wakeups/s
    0.8.12 (0.4.61)                   2.85 to 3.05    7.53 to 7.58
    0.4.78 with tam-lets 0.3.2        2.71 to 2.76    7.51 to 7.60
      each of five applets            0.000           0.000

Each applet with a bar item uses 0.30 to 0.35 MB of its own before its
panel opens. The calendar was not running, since its panel was not opened.
