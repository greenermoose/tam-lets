# Principles

1. **An applet can fail alone.** It shares no memory with the dock, and
   the dock never waits for it.
2. **Nothing runs at rest.** An applet wakes when something is due, when a
   file it follows changes, or when someone uses it. It has no repeating
   timer while its panel is closed.
3. **Small until used.** An applet connects to the display when its panel
   first opens. Before that it should use less than 3 MB.
4. **The dock draws the bar.** An applet sends its icon and label and
   draws only its own panel.
5. **Names do not change.** Widget IDs, settings, cache and state files
   keep the names they had inside `tam-dock`, so an older dock still finds
   them.
6. **Three libraries:** the C library, `libtam` and `tam-atom`. It builds
   with glibc and with musl.
7. **Private by default.** Caches are readable only by their owner. A
   request says no more than the server needs.
