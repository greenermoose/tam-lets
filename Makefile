# tam-lets: the applets in tam-dock's bar. Plain Make; no other build system.
#
#   make            build build/tam-lets
#   make test       unit tests, with this test in the dock's place
#   make sanitize   the same tests with ASan and UBSan, in build/sanitize
#   make install    install to PREFIX (default $HOME/.local)
#   make uninstall  remove what install put there
#   make clean      remove build/
#
# The only dependencies are the C library, libtam and tam-atom, the last two
# linked statically. They come from the clones beside this one, or from
# LIBTAM_PREFIX and ATOM_PREFIX when those are given.

LUA ?= lua5.5
TIMING ?= 1
export TIMING

# The timer needs Lua 5.5 with the bit and ffi modules that tam-moon installs.
# Without them, or with "make MAKE_TIMER=", the same stages run without
# progress lines, times, stall checks or the block on sudo and pkexec in tests.
ifneq ($(origin MAKE_TIMER),command line)
MAKE_TIMER  := $(LUA) $(CURDIR)/tools/make-timer.lua
ifneq ($(shell TAM_MAKE_STAGE_WAIT_FILE= $(MAKE_TIMER) wait true >/dev/null 2>&1 && echo yes),yes)
MAKE_TIMER  :=
ifeq ($(MAKELEVEL),0)
$(warning no timing, stall checks or root block: $(LUA) cannot load bit and ffi; install tam-moon)
endif
endif
endif
RUN_SESSION  = $(if $(MAKE_TIMER),$(MAKE_TIMER) session,sh -c 'shift; exec "$$@"' _)
RUN_STAGE    = $(if $(MAKE_TIMER),$(MAKE_TIMER) run,sh -c 'shift; exec "$$@"' _)
RUN_EACH     = $(if $(MAKE_TIMER),$(MAKE_TIMER) each,sh -c 'shift; for c; do sh -c "$$c" || exit 1; done' _)
# Build stages use every CPU, or share the jobs of an outer "make -j".
JOBS        ?= $(shell nproc)
PAR          = $(if $(findstring jobserver,$(MAKEFLAGS)),,-j$(JOBS))

PREFIX ?= $(HOME)/.local
BINDIR ?= $(PREFIX)/bin
LIBTAM_DIR ?= ../libtam
ATOM_DIR ?= ../tam-atom
LIBTAM_LIBDIR = $(if $(LIBTAM_PREFIX),$(LIBTAM_PREFIX)/lib,$(LIBTAM_DIR)/build)
LIBTAM_INCLUDE = $(or $(LIBTAM_PREFIX),$(LIBTAM_DIR))/include
ATOM_LIBDIR = $(if $(ATOM_PREFIX),$(ATOM_PREFIX)/lib,$(ATOM_DIR)/build)
ATOM_INCLUDE = $(or $(ATOM_PREFIX),$(ATOM_DIR))/include

# Where objects and binaries go; make sanitize uses build/sanitize.
B ?= build
VERSION := $(shell tr -d '[:space:]' < VERSION)

CFLAGS ?= -O2 -g
override CFLAGS += -std=c17 -Wall -Wextra -Wpedantic -Wshadow -Wvla \
	-D_GNU_SOURCE -DLETS_VERSION='"$(VERSION)"' \
	-Isrc $(shell pkg-config --cflags dbus-1) -I$(ATOM_INCLUDE) -I$(ATOM_DIR)/build/include -I$(LIBTAM_INCLUDE) \
	-ffile-prefix-map=$(CURDIR)=. -MMD -MP
# Leave out what no applet uses.
override CFLAGS += -ffunction-sections -fdata-sections
LIBS = $(ATOM_LIBDIR)/libatom.a $(LIBTAM_LIBDIR)/libtam-dbus.a $(LIBTAM_LIBDIR)/libtam-keymap.a \
	$(LIBTAM_LIBDIR)/libtam.a
LDLIBS = $(LIBS) $(shell pkg-config --libs dbus-1) -lm -Wl,--gc-sections

OBJS = $(patsubst src/%.c,$(B)/%.o,$(wildcard src/*.c))
TESTS = $(B)/tests/test_agents $(B)/tests/test_calendar $(B)/tests/test_monitor $(B)/tests/test_sysinfo $(B)/tests/test_tides $(B)/tests/test_weather $(B)/tests/test_applet

all:
	+@$(RUN_SESSION) "tam-lets: all" $(MAKE) --no-print-directory _all

_all:
	@$(RUN_STAGE) "Build tam-lets" $(MAKE) $(PAR) --no-print-directory $(B)/tam-lets

$(B)/tam-lets: $(OBJS) $(LIBS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

$(B)/%.o: src/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c -o $@ $<

# main.c reports the version, so rebuild it when VERSION changes.
$(B)/main.o: VERSION

# This one runs the program, and the frame with an applet of its own.
$(B)/tests/test_applet: tests/test_applet.c $(B)/applet.o $(B)/text.o $(LIBS)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(B)/applet.o $(B)/text.o $(LDLIBS)

# The others include the applet they check.
$(B)/tests/test_%: tests/test_%.c $(OBJS) $(LIBS)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< \
		$(filter-out $(B)/main.o $(B)/$*.o,$(OBJS)) $(LDLIBS)

# The calendar's event helper; the dock installs the fetcher it uses.
CLOCK_DIR = share/tamlinux/plugins/fred.clock

# The helpers of the monitor applet.
MONITOR_DIR = share/tamlinux/plugins/fred.monitor
MONITOR_BINS = $(wildcard src/plugins/fred.monitor/fred-monitor-*)

# The collectors of the Agents applet, installed beside the program.
AGENT_DIR = share/tamlinux/plugins/fred.agents
AGENT_BINS = $(wildcard src/plugins/fred.agents/bin/*)
# Their tests run with the Lua harness of the tam-twig clone beside this one.
# One of them waits 12 seconds for a helper that never answers.
TWIG_DIR ?= ../tam-twig
AGENT_TESTS = $(wildcard tests/agents/test_*.lua) $(wildcard tests/clock/test_*.lua) $(wildcard tests/monitor/test_*.lua)

test:
	+@$(RUN_SESSION) "tam-lets: test" $(MAKE) --no-print-directory _test

_test:
	@$(RUN_STAGE) "Build tam-lets" $(MAKE) $(PAR) --no-print-directory $(B)/tam-lets
	@$(RUN_STAGE) "Build unit tests" $(MAKE) $(PAR) --no-print-directory $(TESTS)
	@$(RUN_EACH) "Unit tests" "$(B)/tests/test_agents" "$(B)/tests/test_calendar" "$(B)/tests/test_monitor" "$(B)/tests/test_sysinfo" "$(B)/tests/test_tides" "$(B)/tests/test_weather" \
		"$(B)/tests/test_applet $(B)/tam-lets" \
		"test \"\$$($(B)/tam-lets --version)\" = 'tam-lets $(VERSION)'"
	@TAM_STALL_LIMIT=30 $(RUN_EACH) "Collector tests" $(foreach t,$(AGENT_TESTS),"$(LUA) $(TWIG_DIR)/tests/run.lua $(t)")

sanitize:
	+@$(RUN_SESSION) "tam-lets: sanitize" $(MAKE) --no-print-directory _sanitize

_sanitize:
	+@$(MAKE) --no-print-directory B=build/sanitize \
		CFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all' \
		_test

install:
	+@$(RUN_SESSION) "tam-lets: install" $(MAKE) --no-print-directory _install

_install:
	@$(RUN_STAGE) "Build tam-lets" $(MAKE) $(PAR) --no-print-directory $(B)/tam-lets
	@$(RUN_STAGE) "Install tam-lets" install -Dm755 $(B)/tam-lets \
		"$(DESTDIR)$(BINDIR)/tam-lets"
	@$(RUN_STAGE) "Install agent collectors" $(MAKE) --no-print-directory _install-agents
	@$(RUN_STAGE) "Install monitor helpers" $(MAKE) --no-print-directory _install-monitor
	@$(RUN_STAGE) "Install calendar helper" install -Dm755 src/plugins/fred.clock/manage-event.lua \
		"$(DESTDIR)$(PREFIX)/$(CLOCK_DIR)/manage-event.lua"

_install-monitor:
	mkdir -p "$(DESTDIR)$(PREFIX)/$(MONITOR_DIR)"
	install -m755 $(MONITOR_BINS) "$(DESTDIR)$(PREFIX)/$(MONITOR_DIR)"
	install -m644 src/plugins/fred.monitor/LICENSE "$(DESTDIR)$(PREFIX)/$(MONITOR_DIR)"

_install-agents:
	mkdir -p "$(DESTDIR)$(PREFIX)/$(AGENT_DIR)/bin"
	install -m755 $(AGENT_BINS) "$(DESTDIR)$(PREFIX)/$(AGENT_DIR)/bin"
	install -m644 src/plugins/fred.agents/collector.lua "$(DESTDIR)$(PREFIX)/$(AGENT_DIR)"
	install -m644 src/plugins/fred.agents/LICENSE "$(DESTDIR)$(PREFIX)/$(AGENT_DIR)"

uninstall:
	+@$(RUN_SESSION) "tam-lets: uninstall" $(MAKE) --no-print-directory _uninstall

_uninstall:
	@$(RUN_STAGE) "Uninstall tam-lets" rm -f "$(DESTDIR)$(BINDIR)/tam-lets"
	@$(RUN_STAGE) "Uninstall calendar helper" rm -f "$(DESTDIR)$(PREFIX)/$(CLOCK_DIR)/manage-event.lua"
	@$(RUN_STAGE) "Uninstall monitor helpers" rm -rf "$(DESTDIR)$(PREFIX)/$(MONITOR_DIR)"
	@$(RUN_STAGE) "Uninstall agent collectors" rm -rf "$(DESTDIR)$(PREFIX)/$(AGENT_DIR)"

clean:
	+@$(RUN_SESSION) "tam-lets: clean" $(MAKE) --no-print-directory _clean

_clean:
	@$(RUN_STAGE) "Remove build output" rm -rf build

.PHONY: _install-agents _install-monitor all _all test _test sanitize _sanitize install _install uninstall _uninstall clean _clean

-include $(shell find $(B) -name '*.d' 2>/dev/null)
