# markee — Simulated 72x16 24-bit RGB LED Matrix Display

TARGET      := markee
TEST_TARGET := test_api

CC          ?= cc
INSTALL     ?= install
INSTALL_PROGRAM ?= $(INSTALL) -m 0755
INSTALL_DATA    ?= $(INSTALL) -m 0644
PKG_CONFIG  ?= pkg-config
PYTHON      ?= python3
DEFAULT_PREFIX := $(shell \
	if [ -n "$$HOME" ]; then \
		if [ -d "$$HOME/.local/bin" ] && [ -w "$$HOME/.local/bin" ]; then echo "$$HOME/.local"; \
		elif [ ! -e "$$HOME/.local/bin" ] && [ -d "$$HOME/.local" ] && [ -w "$$HOME/.local" ]; then echo "$$HOME/.local"; \
		elif [ ! -e "$$HOME/.local" ] && [ -w "$$HOME" ]; then echo "$$HOME/.local"; \
		else echo "/usr/local"; fi; \
	else echo "/usr/local"; fi)
PREFIX      ?= $(DEFAULT_PREFIX)
BINDIR      ?= $(PREFIX)/bin
DATADIR     ?= $(PREFIX)/share
MANDIR      ?= $(DATADIR)/man/man1
DOCDIR      ?= $(DATADIR)/doc/$(TARGET)
BASHCOMPDIR ?= $(DATADIR)/bash-completion/completions
ZSHCOMPDIR  ?= $(DATADIR)/zsh/site-functions
FISHCOMPDIR ?= $(DATADIR)/fish/vendor_completions.d
ICONDIR     ?= $(DATADIR)/icons/hicolor
# systemd looks for user units in ~/.local/share/systemd/user for a per-user install.
ifeq ($(PREFIX),$(HOME)/.local)
SYSTEMDUSERDIR ?= $(DATADIR)/systemd/user
else
SYSTEMDUSERDIR ?= $(PREFIX)/lib/systemd/user
endif

SRC_DIR         := src
INC_DIR         := include
THIRD_PARTY_DIR := third_party
TEST_DIR        := tests
BUILD_DIR       := build

CORE_SRCS   := $(SRC_DIR)/activity.c \
               $(SRC_DIR)/appq.c \
               $(SRC_DIR)/audio.c \
               $(SRC_DIR)/canvas_soft.c \
               $(SRC_DIR)/cli.c \
               $(SRC_DIR)/display.c \
               $(SRC_DIR)/draw.c \
               $(SRC_DIR)/gif.c \
               $(SRC_DIR)/hooks.c \
               $(SRC_DIR)/ini.c \
               $(SRC_DIR)/ipc.c \
               $(SRC_DIR)/json.c \
               $(SRC_DIR)/keychain.c \
               $(SRC_DIR)/log.c \
               $(SRC_DIR)/mdns.c \
               $(SRC_DIR)/png_codec.c \
               $(SRC_DIR)/programs.c \
               $(SRC_DIR)/renderer.c \
               $(SRC_DIR)/server.c \
               $(SRC_DIR)/tray.c \
               $(SRC_DIR)/url.c \
               $(SRC_DIR)/wlayer.c \
               $(SRC_DIR)/webui.c

SRCS        := $(SRC_DIR)/main.c \
               $(CORE_SRCS)

LUA_SRC       := $(THIRD_PARTY_DIR)/lua/onelua.c
LUA_OBJ       := $(BUILD_DIR)/lua.o
LUA_SAN_OBJ   := $(BUILD_DIR)/lua_san.o
LUA_PROGS     := examples/lua/clock.lua \
                 examples/lua/weather.lua \
                 examples/lua/life.lua \
                 examples/lua/shapes.lua \
                 examples/lua/plasma.lua \
                 examples/lua/jump.lua \
                 examples/lua/pomodoro.lua \
                 examples/lua/sky.lua \
                 examples/lua/sysmon.lua \
                 examples/lua/carousel.lua \
                 examples/lua/now_playing.lua \
                 examples/lua/uptime.lua \
                 examples/lua/next_meeting.lua \
                 examples/lua/git_watch.lua \
                 examples/lua/pr_watch.lua \
                 examples/lua/log_watch.lua
LUA_GEN_H     := $(BUILD_DIR)/lua_programs_gen.h
LUA_HOOKS_SRC := examples/lua/hooks.lua
LUA_HOOKS_H   := $(BUILD_DIR)/lua_hooks_gen.h

OBJS          := $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(SRCS)) $(LUA_OBJ)
CORE_OBJS     := $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(CORE_SRCS)) $(LUA_OBJ)
HEADLESS_OBJ  := $(BUILD_DIR)/backend_headless.o
TEST_OBJ      := $(BUILD_DIR)/test_api.o
DEPS          := $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.d,$(SRCS)) $(HEADLESS_OBJ:.o=.d) $(TEST_OBJ:.o=.d)

UNAME_S       := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
DEFAULT_APPDIR := $(shell \
	if [ -w "/Applications" ]; then echo "/Applications"; \
	elif [ -n "$$HOME" ]; then echo "$$HOME/Applications"; \
	else echo "/Applications"; fi)
APPDIR        ?= $(DEFAULT_APPDIR)
else ifeq ($(UNAME_S),Linux)
APPDIR        ?= $(DATADIR)/applications
endif

RAYLIB_CFLAGS :=
RAYLIB_LIBS   :=
PLATFORM_LIBS :=
ifeq ($(UNAME_S),Darwin)
  # Native macOS backend (AppKit + Metal + CoreAnimation + CoreAudio): zero external deps.
  PLATFORM_LIBS := -framework IOKit -framework CoreFoundation -framework CoreAudio -framework AudioToolbox -framework Metal -framework QuartzCore -framework Cocoa -framework Carbon -framework Security -framework ServiceManagement -framework UniformTypeIdentifiers
  OBJS += $(BUILD_DIR)/backend_macos.o $(BUILD_DIR)/macos_ui.o
  DEPS += $(BUILD_DIR)/backend_macos.d $(BUILD_DIR)/macos_ui.d
else
  # Detect raylib flags via pkg-config with standard Linux fallbacks.
  RAYLIB_CFLAGS := $(shell $(PKG_CONFIG) --cflags raylib 2>/dev/null)
  RAYLIB_LIBS   := $(shell $(PKG_CONFIG) --libs raylib 2>/dev/null)
  ifeq ($(strip $(RAYLIB_LIBS)),)
    RAYLIB_LIBS := -lraylib -lGL -lm -ldl -lrt -lX11
  endif
  OBJS += $(BUILD_DIR)/backend_raylib.o
  DEPS += $(BUILD_DIR)/backend_raylib.d
  ifeq ($(UNAME_S),Linux)
    PLATFORM_LIBS := -ldl
  endif
endif

WARN_FLAGS    ?= -Wall -Wextra -Wpedantic
OPT_FLAGS     ?= -O2
CPPFLAGS      ?=
CFLAGS        ?= $(OPT_FLAGS)
LDFLAGS       ?=
LDLIBS        ?=

PROJ_CPPFLAGS := -I$(INC_DIR) -I$(BUILD_DIR) -isystem $(THIRD_PARTY_DIR) -isystem $(THIRD_PARTY_DIR)/lua
ALL_CPPFLAGS   = $(PROJ_CPPFLAGS) $(CPPFLAGS)
ALL_CFLAGS     = -std=c11 $(WARN_FLAGS) $(CFLAGS)
ALL_OBJCFLAGS  = $(filter-out -std=c11 -Wpedantic,$(ALL_CFLAGS)) -fobjc-arc
ALL_LDFLAGS    = $(LDFLAGS)
DEPFLAGS      := -MMD -MP
CORE_LDLIBS    = $(PLATFORM_LIBS) -lpthread -lm $(LDLIBS)
ALL_LDLIBS     = $(RAYLIB_LIBS) $(CORE_LDLIBS)
SAN_FLAGS     := -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
SAN_TARGET    := test_api_san
FUZZ_DIR      := $(TEST_DIR)/fuzz
FUZZ_OUT      := $(BUILD_DIR)/fuzz

.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

.PHONY: all debug release run check test bench bench-save bench-git bench-list snapshots sanitize sanitize-build fuzz-smoke fuzz app tarball clean distclean install uninstall help

all: $(TARGET)

debug:
	$(MAKE) clean
	$(MAKE) OPT_FLAGS="$(if $(filter command line,$(origin OPT_FLAGS)),$(OPT_FLAGS),-O0 -g -DDEBUG)" $(TARGET)

release:
	$(MAKE) clean
	$(MAKE) OPT_FLAGS="$(if $(filter command line,$(origin OPT_FLAGS)),$(OPT_FLAGS),-O3 -DNDEBUG)" $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(ALL_CFLAGS) $(ALL_LDFLAGS) -o $@ $^ $(ALL_LDLIBS)

$(TEST_TARGET): $(CORE_OBJS) $(HEADLESS_OBJ) $(TEST_OBJ)
	$(CC) $(ALL_CFLAGS) $(ALL_LDFLAGS) -o $@ $^ $(CORE_LDLIBS)

$(LUA_GEN_H): $(LUA_PROGS) packaging/embed_lua.sh | $(BUILD_DIR)
	./packaging/embed_lua.sh $@ $(LUA_PROGS)

$(LUA_HOOKS_H): $(LUA_HOOKS_SRC) packaging/embed_lua.sh | $(BUILD_DIR)
	./packaging/embed_lua.sh $@ $(LUA_HOOKS_SRC)

$(LUA_OBJ): $(LUA_SRC) | $(BUILD_DIR)
	$(CC) -std=c11 $(CFLAGS) -I$(THIRD_PARTY_DIR)/lua $(CPPFLAGS) -c -o $@ $<

$(LUA_SAN_OBJ): $(LUA_SRC) | $(BUILD_DIR)
	$(CC) -std=c11 $(SAN_FLAGS) -I$(THIRD_PARTY_DIR)/lua $(CPPFLAGS) -c -o $@ $<

$(BUILD_DIR)/programs.o: $(LUA_GEN_H)
$(BUILD_DIR)/hooks.o: $(LUA_HOOKS_H)

$(BUILD_DIR)/backend_raylib.o: $(SRC_DIR)/backend_raylib.c | $(BUILD_DIR)
	$(CC) $(ALL_CPPFLAGS) $(RAYLIB_CFLAGS) $(ALL_CFLAGS) $(DEPFLAGS) -c -o $@ $<

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c | $(BUILD_DIR)
	$(CC) $(ALL_CPPFLAGS) $(ALL_CFLAGS) $(DEPFLAGS) -c -o $@ $<

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.m | $(BUILD_DIR)
	$(CC) $(ALL_CPPFLAGS) $(ALL_OBJCFLAGS) $(DEPFLAGS) -c -o $@ $<

$(BUILD_DIR)/test_api.o: $(TEST_DIR)/test_api.c | $(BUILD_DIR)
	$(CC) $(ALL_CPPFLAGS) $(ALL_CFLAGS) $(DEPFLAGS) -c -o $@ $<

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

run: $(TARGET)
	./$(TARGET)

check: test

ifeq ($(UNAME_S),Darwin)
# Recompiles the backend with MK_METAL_SELFTEST so the selftest never ships in the markee binary.
$(BUILD_DIR)/test_metal: $(CORE_OBJS) $(BUILD_DIR)/macos_ui.o $(SRC_DIR)/backend_macos.m $(TEST_DIR)/test_metal.m | $(BUILD_DIR)
	$(CC) $(ALL_CPPFLAGS) $(ALL_OBJCFLAGS) $(ALL_LDFLAGS) -DMK_METAL_SELFTEST -o $@ $(TEST_DIR)/test_metal.m $(SRC_DIR)/backend_macos.m $(CORE_OBJS) $(BUILD_DIR)/macos_ui.o $(CORE_LDLIBS)

BENCH_RAYLIB_CFLAGS := $(shell $(PKG_CONFIG) --cflags raylib 2>/dev/null)
BENCH_RAYLIB_LIBS   := $(shell $(PKG_CONFIG) --libs raylib 2>/dev/null)

$(BUILD_DIR)/bench_metal: $(CORE_OBJS) $(BUILD_DIR)/macos_ui.o $(SRC_DIR)/backend_macos.m $(TEST_DIR)/bench_backends.c | $(BUILD_DIR)
	$(CC) $(ALL_CPPFLAGS) $(ALL_OBJCFLAGS) -DMK_METAL_BENCH -c -o $(BUILD_DIR)/backend_macos_bench.o $(SRC_DIR)/backend_macos.m
	$(CC) $(ALL_CPPFLAGS) $(ALL_CFLAGS) $(ALL_LDFLAGS) -DMK_BENCH_METAL -o $@ $(TEST_DIR)/bench_backends.c $(BUILD_DIR)/backend_macos_bench.o $(CORE_OBJS) $(BUILD_DIR)/macos_ui.o $(CORE_LDLIBS)

$(BUILD_DIR)/bench_raylib: $(CORE_OBJS) $(SRC_DIR)/backend_raylib.c $(TEST_DIR)/bench_backends.c | $(BUILD_DIR)
	@if [ -z "$(strip $(BENCH_RAYLIB_LIBS))" ]; then \
		echo "error: raylib not found via pkg-config (install with: brew install raylib)" >&2; \
		exit 1; \
	fi
	$(CC) $(ALL_CPPFLAGS) $(BENCH_RAYLIB_CFLAGS) $(ALL_CFLAGS) -DMK_RAYLIB_BENCH -c -o $(BUILD_DIR)/backend_raylib_bench.o $(SRC_DIR)/backend_raylib.c
	$(CC) $(ALL_CPPFLAGS) $(ALL_CFLAGS) $(ALL_LDFLAGS) -DMK_BENCH_RAYLIB -o $@ $(TEST_DIR)/bench_backends.c $(BUILD_DIR)/backend_raylib_bench.o $(CORE_OBJS) $(BENCH_RAYLIB_LIBS) -framework OpenGL $(CORE_LDLIBS)

bench: $(BUILD_DIR)/bench_metal $(BUILD_DIR)/bench_raylib
	$(PYTHON) $(TEST_DIR)/bench_compare.py $(BUILD_DIR)/bench_metal $(BUILD_DIR)/bench_raylib $(BENCH_ITERS)

test: $(TARGET) $(TEST_TARGET) $(BUILD_DIR)/test_metal
	./$(TEST_TARGET)
	./$(BUILD_DIR)/test_metal
	$(PYTHON) -m unittest discover -s $(TEST_DIR) -p "test_*.py" -v
else
BENCH_GL_LIBS := $(shell $(PKG_CONFIG) --libs gl 2>/dev/null)
ifeq ($(strip $(BENCH_GL_LIBS)),)
  BENCH_GL_LIBS := -lGL
endif
NAME ?= baseline
REF  ?= HEAD

$(BUILD_DIR)/bench_raylib: $(CORE_OBJS) $(SRC_DIR)/backend_raylib.c $(TEST_DIR)/bench_backends.c | $(BUILD_DIR)
	$(CC) $(ALL_CPPFLAGS) $(RAYLIB_CFLAGS) $(ALL_CFLAGS) -DMK_RAYLIB_BENCH -c -o $(BUILD_DIR)/backend_raylib_bench.o $(SRC_DIR)/backend_raylib.c
	$(CC) $(ALL_CPPFLAGS) $(ALL_CFLAGS) $(ALL_LDFLAGS) -DMK_BENCH_RAYLIB -o $@ $(TEST_DIR)/bench_backends.c $(BUILD_DIR)/backend_raylib_bench.o $(CORE_OBJS) $(RAYLIB_LIBS) $(BENCH_GL_LIBS) $(CORE_LDLIBS)

bench: $(BUILD_DIR)/bench_raylib
	$(PYTHON) $(TEST_DIR)/bench_linux.py $(BUILD_DIR)/bench_raylib $(if $(BENCH_ITERS),--iters $(BENCH_ITERS)) $(if $(BASELINE),--baseline $(BASELINE)) $(if $(SAVE),--save $(SAVE)) $(if $(NOTE),--note "$(NOTE)") $(BENCH_ARGS)

bench-save: $(BUILD_DIR)/bench_raylib
	$(PYTHON) $(TEST_DIR)/bench_linux.py $(BUILD_DIR)/bench_raylib --save $(NAME) $(if $(BENCH_ITERS),--iters $(BENCH_ITERS)) $(if $(NOTE),--note "$(NOTE)") $(BENCH_ARGS)

bench-git: $(BUILD_DIR)/bench_raylib
	$(PYTHON) $(TEST_DIR)/bench_linux.py $(BUILD_DIR)/bench_raylib --against-git $(REF) $(if $(BENCH_ITERS),--iters $(BENCH_ITERS)) $(if $(SAVE),--save $(SAVE)) $(if $(NOTE),--note "$(NOTE)") $(BENCH_ARGS)

bench-list:
	$(PYTHON) $(TEST_DIR)/bench_linux.py --list

test: $(TARGET) $(TEST_TARGET)
	./$(TEST_TARGET)
	$(PYTHON) -m unittest discover -s $(TEST_DIR) -p "test_*.py" -v
endif

snapshots: $(TARGET)
	$(PYTHON) $(TEST_DIR)/snapshots.py

$(SAN_TARGET): $(CORE_SRCS) $(SRC_DIR)/backend_headless.c $(TEST_DIR)/test_api.c $(LUA_GEN_H) $(LUA_HOOKS_H) $(LUA_SAN_OBJ)
	$(CC) -std=c11 $(WARN_FLAGS) $(SAN_FLAGS) $(ALL_CPPFLAGS) $(ALL_LDFLAGS) -o $@ $(CORE_SRCS) $(SRC_DIR)/backend_headless.c $(TEST_DIR)/test_api.c $(LUA_SAN_OBJ) $(CORE_LDLIBS)

sanitize-build: $(SAN_TARGET)

sanitize: $(SAN_TARGET)
	./$(SAN_TARGET)

fuzz-smoke: $(LUA_GEN_H) $(LUA_HOOKS_H) $(LUA_SAN_OBJ)
	@mkdir -p $(FUZZ_OUT)
	$(CC) -std=c11 $(WARN_FLAGS) $(SAN_FLAGS) -DFUZZ_STANDALONE -I$(INC_DIR) -I$(FUZZ_DIR) $(CPPFLAGS) $(ALL_LDFLAGS) -o $(FUZZ_OUT)/fuzz_gif $(FUZZ_DIR)/fuzz_gif.c $(SRC_DIR)/gif.c -lm
	$(CC) -std=c11 $(WARN_FLAGS) $(SAN_FLAGS) -DFUZZ_STANDALONE -I$(INC_DIR) -I$(FUZZ_DIR) $(CPPFLAGS) $(ALL_LDFLAGS) -o $(FUZZ_OUT)/fuzz_json $(FUZZ_DIR)/fuzz_json.c $(SRC_DIR)/json.c -lm
	$(CC) -std=c11 $(WARN_FLAGS) $(SAN_FLAGS) -DFUZZ_STANDALONE $(ALL_CPPFLAGS) -I$(FUZZ_DIR) $(ALL_LDFLAGS) -o $(FUZZ_OUT)/fuzz_draw $(FUZZ_DIR)/fuzz_draw.c $(CORE_SRCS) $(SRC_DIR)/backend_headless.c $(LUA_SAN_OBJ) $(CORE_LDLIBS)
	$(CC) -std=c11 $(WARN_FLAGS) $(SAN_FLAGS) -DFUZZ_STANDALONE $(ALL_CPPFLAGS) -I$(FUZZ_DIR) $(ALL_LDFLAGS) -o $(FUZZ_OUT)/fuzz_http $(FUZZ_DIR)/fuzz_http.c $(CORE_SRCS) $(SRC_DIR)/backend_headless.c $(LUA_SAN_OBJ) $(CORE_LDLIBS)
	./$(FUZZ_OUT)/fuzz_gif examples/*.gif
	./$(FUZZ_OUT)/fuzz_json
	./$(FUZZ_OUT)/fuzz_draw
	./$(FUZZ_OUT)/fuzz_http

fuzz: $(LUA_GEN_H) $(LUA_HOOKS_H) $(LUA_SAN_OBJ)
	@mkdir -p $(FUZZ_OUT)
	$(CC) -std=c11 $(WARN_FLAGS) -O1 -g -fsanitize=fuzzer,address,undefined -I$(INC_DIR) -I$(FUZZ_DIR) $(CPPFLAGS) $(ALL_LDFLAGS) -o $(FUZZ_OUT)/libfuzz_gif $(FUZZ_DIR)/fuzz_gif.c $(SRC_DIR)/gif.c -lm
	$(CC) -std=c11 $(WARN_FLAGS) -O1 -g -fsanitize=fuzzer,address,undefined -I$(INC_DIR) -I$(FUZZ_DIR) $(CPPFLAGS) $(ALL_LDFLAGS) -o $(FUZZ_OUT)/libfuzz_json $(FUZZ_DIR)/fuzz_json.c $(SRC_DIR)/json.c -lm
	$(CC) -std=c11 $(WARN_FLAGS) -O1 -g -fsanitize=fuzzer,address,undefined $(ALL_CPPFLAGS) -I$(FUZZ_DIR) $(ALL_LDFLAGS) -o $(FUZZ_OUT)/libfuzz_draw $(FUZZ_DIR)/fuzz_draw.c $(CORE_SRCS) $(SRC_DIR)/backend_headless.c $(LUA_SAN_OBJ) $(CORE_LDLIBS)
	$(CC) -std=c11 $(WARN_FLAGS) -O1 -g -fsanitize=fuzzer,address,undefined $(ALL_CPPFLAGS) -I$(FUZZ_DIR) $(ALL_LDFLAGS) -o $(FUZZ_OUT)/libfuzz_http $(FUZZ_DIR)/fuzz_http.c $(CORE_SRCS) $(SRC_DIR)/backend_headless.c $(LUA_SAN_OBJ) $(CORE_LDLIBS)

app: $(TARGET)
	./packaging/build-macos-app.sh

tarball: $(TARGET)
	./packaging/build-tarball.sh

install: all
	$(INSTALL) -d "$(DESTDIR)$(BINDIR)"
	$(INSTALL_PROGRAM) $(TARGET) "$(DESTDIR)$(BINDIR)/$(TARGET)"
	$(INSTALL) -d "$(DESTDIR)$(MANDIR)"
	$(INSTALL_DATA) docs/markee.1 "$(DESTDIR)$(MANDIR)/markee.1"
	$(INSTALL) -d "$(DESTDIR)$(DOCDIR)"
	$(INSTALL_DATA) README.md LICENSE docs/API.md "$(DESTDIR)$(DOCDIR)/"
	$(INSTALL) -d "$(DESTDIR)$(BASHCOMPDIR)" "$(DESTDIR)$(ZSHCOMPDIR)" "$(DESTDIR)$(FISHCOMPDIR)"
	$(INSTALL_DATA) completions/markee.bash "$(DESTDIR)$(BASHCOMPDIR)/markee"
	$(INSTALL_DATA) completions/_markee "$(DESTDIR)$(ZSHCOMPDIR)/_markee"
	$(INSTALL_DATA) completions/markee.fish "$(DESTDIR)$(FISHCOMPDIR)/markee.fish"
ifeq ($(UNAME_S),Darwin)
	@DEST_APP="$(DESTDIR)$(APPDIR)/Markee.app"; \
	DO_INSTALL=1; \
	if [ -e "$$DEST_APP" ] && [ "$(FORCE)" != "1" ] && [ -t 0 ]; then \
		printf "Overwrite existing %s? [y/N] " "$$DEST_APP"; \
		read ans || ans=""; \
		case "$$ans" in \
			[yY]|[yY][eE][sS]) ;; \
			*) DO_INSTALL=0; echo "Skipped installing $$DEST_APP" ;; \
		esac; \
	fi; \
	if [ "$$DO_INSTALL" = "1" ]; then \
		./packaging/build-macos-app.sh; \
		mkdir -p "$(DESTDIR)$(APPDIR)"; \
		rm -rf "$$DEST_APP"; \
		cp -R "$(BUILD_DIR)/Markee.app" "$$DEST_APP"; \
		echo "Installed $$DEST_APP"; \
	fi
else ifeq ($(UNAME_S),Linux)
	$(INSTALL) -d "$(DESTDIR)$(APPDIR)"
	sed 's|@BINDIR@|$(BINDIR)|g' packaging/linux/markee.desktop.in > "$(DESTDIR)$(APPDIR)/markee.desktop"
	chmod 0644 "$(DESTDIR)$(APPDIR)/markee.desktop"
	$(INSTALL) -d "$(DESTDIR)$(ICONDIR)/scalable/apps"
	$(INSTALL_DATA) packaging/linux/markee.svg "$(DESTDIR)$(ICONDIR)/scalable/apps/markee.svg"
	$(INSTALL) -d "$(DESTDIR)$(SYSTEMDUSERDIR)"
	sed 's|@BINDIR@|$(BINDIR)|g' packaging/linux/markee.service.in > "$(DESTDIR)$(SYSTEMDUSERDIR)/markee.service"
	chmod 0644 "$(DESTDIR)$(SYSTEMDUSERDIR)/markee.service"
	$(INSTALL_DATA) packaging/linux/markee.socket "$(DESTDIR)$(SYSTEMDUSERDIR)/markee.socket"
	for s in 48 128 256; do \
		$(INSTALL) -d "$(DESTDIR)$(ICONDIR)/$${s}x$${s}/apps"; \
		$(INSTALL_DATA) packaging/linux/markee-$$s.png "$(DESTDIR)$(ICONDIR)/$${s}x$${s}/apps/markee.png"; \
	done
	@if [ -z "$(DESTDIR)" ]; then \
		command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$(APPDIR)" 2>/dev/null; \
		command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -q -t "$(ICONDIR)" 2>/dev/null; \
		true; \
	fi
endif
	@if [ -z "$(DESTDIR)" ]; then \
		case ":$$PATH:" in \
			*":$(BINDIR):"*) ;; \
			*) echo "Note: $(BINDIR) is not in your PATH" ;; \
		esac; \
	fi

uninstall:
	rm -f "$(DESTDIR)$(BINDIR)/$(TARGET)"
	rm -f "$(DESTDIR)$(MANDIR)/markee.1"
	rm -rf "$(DESTDIR)$(DOCDIR)"
	rm -f "$(DESTDIR)$(BASHCOMPDIR)/markee"
	rm -f "$(DESTDIR)$(ZSHCOMPDIR)/_markee"
	rm -f "$(DESTDIR)$(FISHCOMPDIR)/markee.fish"
ifeq ($(UNAME_S),Darwin)
	rm -rf "$(DESTDIR)$(APPDIR)/Markee.app"
else ifeq ($(UNAME_S),Linux)
	rm -f "$(DESTDIR)$(APPDIR)/markee.desktop"
	rm -f "$(DESTDIR)$(ICONDIR)/scalable/apps/markee.svg"
	rm -f "$(DESTDIR)$(SYSTEMDUSERDIR)/markee.service" "$(DESTDIR)$(SYSTEMDUSERDIR)/markee.socket"
	for s in 48 128 256; do rm -f "$(DESTDIR)$(ICONDIR)/$${s}x$${s}/apps/markee.png"; done
	@if [ -z "$(DESTDIR)" ] && command -v update-desktop-database >/dev/null 2>&1; then \
		update-desktop-database "$(APPDIR)" 2>/dev/null || true; \
	fi
endif

clean:
	rm -rf $(BUILD_DIR) $(TARGET) $(TEST_TARGET) $(SAN_TARGET) $(SAN_TARGET).dSYM

distclean: clean
	rm -f snapshot.png recording.gif

help:
	@echo "markee build targets:"
	@echo "  make [all]      Build $(TARGET) (default)"
	@echo "  make debug      Rebuild with debug symbols (-O0 -g -DDEBUG)"
	@echo "  make release    Rebuild with full optimization (-O3 -DNDEBUG)"
	@echo "  make run        Build and launch ./$(TARGET)"
	@echo "  make check      Build and run the C unit, socket API, and Python test suites (alias: test)"
	@echo "  make bench      Run GPU rendering benchmark (macOS: Metal vs Raylib; Linux: Raylib vs saved baseline)"
	@echo "  make bench-save Save a named Linux benchmark baseline in .bench/ (NAME=baseline)"
	@echo "  make bench-git  A/B benchmark current Linux tree against a git ref (REF=HEAD)"
	@echo "  make bench-list List saved Linux benchmark runs in .bench/"
	@echo "  make snapshots  Render deterministic visual snapshot gallery in build/snapshots/"
	@echo "  make sanitize   Build and run tests with ASan + UBSan"
	@echo "  make fuzz-smoke Build and run standalone ASan/UBSan parser fuzzers"
	@echo "  make fuzz       Build libFuzzer binaries (requires LLVM clang)"
	@echo "  make app        Build macOS Markee.app bundle in build/Markee.app"
	@echo "  make tarball    Build release tarball in build/"
	@echo "  make install    Install binary, man page, docs, completions, and native app (Markee.app / markee.desktop)"
	@echo "  make uninstall  Remove installed binary, man page, docs, completions, and native app"
	@echo "  make clean      Remove build artifacts and binaries"
	@echo "  make distclean  Clean everything including snapshot.png and recording.gif"

-include $(DEPS)
