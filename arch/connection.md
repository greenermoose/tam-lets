# The connection to tam-dock

`tam-dock` runs `tam-lets NAME` with one end of a connected socket pair as
standard input. There is no socket file. When either side ends, the other
sees the connection close: the applet exits, and the dock removes the item.

A message is one line: a name and `key=value` fields separated by tabs, as
`tam_link` in `libtam` reads and writes them. Either side ignores a message
or a field it does not know.

## From the dock

| Message | Fields | Meaning |
| --- | --- | --- |
| `hello` | `version` `id` `settings` | First. The applet exits when it does not speak that version |
| `open` | `output` `edge` `x` `bar` `gap` `hover` `back` `serial` | Open the panel, replacing an open one |
| `close` | | Close it |
| `pin` | | Keep a hover-opened panel open after pointer leave |
| `click` | `button` | The `middle` or `right` button on the item |
| `action` | `name` | One of the calls the applet listed |
| `settings` | `json` | The applet's settings have changed |
| `saved` | `ok` | The answer to `save`: 1, or 0 when nothing was written |

`x` is the panel's left side in logical pixels; without it the panel is
centered. `bar` is the height of the bar, and `gap` is the same height when
the bar does not reserve its space, or 0. `hover` is 1 when the pointer
opened the panel without a click. `back` is 1 when it was opened from
Overflow. `serial` numbers the opening.

## From the applet

| Message | Fields | Meaning |
| --- | --- | --- |
| `ready` | `version` `actions` | The answer to `hello` |
| `item` | `icon` `text` `style` `shown` `color` `phase` | What the bar shows |
| `panel` | `serial` `state` | See below |
| `done` | | A `click` or `action` was received |
| `changed` | | A file the dock reads was written; read it again |
| `save` | `json` | Replace these settings. See below |

`style` is `normal` or `alert`. `icon` and `text` are at most 128 bytes
each. `color` is optional; when present it is `#rrggbb` for the bar item's
foreground. `phase` is optional; for tides it is `0`..`999` for the position
in a low → high → low cycle (`0` = low, `250` = rising, `500` = high,
`750` = falling), so the dock can draw a mini tide curve with a moving dot.
The bar shows nothing before the first `item`.

`state` is one of:

- `open`, or `closed` when the panel closed from its side or could not open
- `entered` and `left`, for the pointer
- `pinned`, when a panel opened by hovering was used and so stays open
- `back`, when it closed with its Back button

The dock ignores a `panel` with an older `serial`.

## Settings

An applet's settings are its entry in the dock's `settings.json`: one JSON
object, such as `{"id":"fred.weather","unit":"metric"}`. `hello` carries it,
so the first `item` can already follow it, and leaves the field out when there
is no entry. `settings` follows each time the entry changes, with `{}` when it
is gone.

Only the dock writes that file. `save` holds a JSON object with the keys to
replace; the dock keeps the entry's other keys and every other widget's
settings, and ignores `id`. The applet then gets `settings` with the new
entry, if it differs, and `saved`. The dock answers `ok=0` and changes nothing
when the file is not one it can read, or changed while it was being replaced.

An entry too long for one message is not sent. The journal says so.

## Rules

The dock ends an applet that breaks the format, saves something other than a
JSON object, sends more than 200 messages
in a second, does not read its messages, or has not answered an `open`,
`click` or `action` from more than a second ago when the next one comes. It
starts the applet once more. After a second failure within ten minutes it
leaves the applet out until its layout changes or `tam-shell` reloads it.
The journal says why.
