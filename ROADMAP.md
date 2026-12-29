# tam-lets roadmap

`tam-lets` holds the applets of the Tamlinux dock, each in a process of its
own.

- **Current version:** `0.4.2` (branch `dev`)
- **Progress:** Phase PH01 in progress: tides, weather, agents and system
  information, the calendar and the monitor moved out of `tam-dock`
- **Versioning:** Semantic versioning; a minor version for each step of the
  move, a patch for fixes.

## Phase summary

| Phase | Versions | Goal | Plan | Status |
| --- | --- | --- | --- | --- |
| **PH01** | 0.1.0–0.3.x | Move six applets out of `tam-dock` without a change anyone notices | [P01-applets.md](plans/P01-applets.md) | In progress |

## Phases and milestones

### Phase PH01: Applets of their own (0.1.0–0.3.x) — [P01-applets.md](plans/P01-applets.md)

| Version | Milestone | Status |
| --- | --- | --- |
| **0.1.0** | The connection to the dock, and tides | Done. Fred accepted tides on Tamlinux 0.9.1 |
| **0.2.0** | Weather, and settings that an applet reads and saves through the dock | Built and tested; Fred has not tried it |
| **0.2.1** | Agents, with the usage scripts | Built and tested; Fred has not tried it |
| **0.2.2** | System information | Built and tested; Fred has not tried it |
| **0.3.0** | Calendar | Built and tested; Fred has not tried it |
| **0.3.1** | Monitor | Built and tested; Fred has not tried it |
| **0.3.2** | Usage scripts read only new or changed sessions | Built and tested; in use on bosgame since 2026-12-28 |
| **0.4.0** | Words on the dock for weather, tides and agents | Built and tested; Fred has not tried it |
| **0.3.x** | All six measured together | In progress |

## How a milestone is done

A milestone is done when its acceptance checks in the phase plan pass and
Fred has tried the build. When a milestone lands, bump `VERSION`, update the
phase plan's status, and update this roadmap in the same change.
