# tam-lets roadmap

`tam-lets` holds the applets of the Tamlinux dock, each in a process of its
own.

- **Current version:** `0.1.0` (branch `dev`)
- **Progress:** Phase PH01 in progress: tides moved out of `tam-dock`; Fred
  tries it before weather follows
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
| **0.1.0** | The connection to the dock, and tides | In progress: built and tested, waits for Fred's trial |
| **0.2.x** | Weather, agents and system information | Planned |
| **0.3.x** | Calendar and monitor; all six measured together | Planned |

## How a milestone is done

A milestone is done when its acceptance checks in the phase plan pass and
Fred has tried the build. When a milestone lands, bump `VERSION`, update the
phase plan's status, and update this roadmap in the same change.
