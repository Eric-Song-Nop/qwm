# qwm Makefile (C17, minimal dependencies)
CC ?= gcc
AR ?= ar
CFLAGS_BASE := -std=c17 -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE -Iinclude -Isrc \
               -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion -Wsign-conversion \
               -fno-omit-frame-pointer
CFLAGS_OPT  := $(CFLAGS_BASE) -O2 -DNDEBUG
CFLAGS_SAN  := $(CFLAGS_BASE) -O1 -g -fsanitize=address,undefined
LDFLAGS_SAN := -fsanitize=address,undefined

BUILD_DIR := build

XCB_PKGS := xcb xcb-composite xcb-damage xcb-shm xcb-xfixes xcb-xinput xcb-xtest xcb-sync xcb-icccm xcb-ewmh xcb-keysyms
XCB_CFLAGS := $(shell pkg-config --cflags $(XCB_PKGS) 2>/dev/null)
XCB_LIBS   := $(shell pkg-config --libs $(XCB_PKGS) 2>/dev/null)

CORE_SRCS   := $(wildcard src/core/*.c)
SYS_SRCS    := $(wildcard src/sys/*.c)
X11_SRCS    := $(wildcard src/x11/*.c)
EXT_SRCS    := $(wildcard src/ext/*.c)
DAEMON_SRCS := $(wildcard src/daemon/*.c)
CLIENT_SRCS := $(wildcard src/client/*.c)
CLI_SRCS    := $(wildcard src/cli/*.c)

.PHONY: all clean phase0 static-check test-unit help

help:
	@echo "Targets: all, clean, phase0, static-check, test-unit"
	@echo "Full verification: ./scripts/check.sh {phase0|static|unit|framac|cbmc|fuzz|e2e|all}"

all: $(BUILD_DIR)/qwmd $(BUILD_DIR)/libqwm.a $(BUILD_DIR)/qwm

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/qwmd: $(CORE_SRCS) $(SYS_SRCS) $(X11_SRCS) $(EXT_SRCS) $(DAEMON_SRCS) | $(BUILD_DIR)
	@if [ -n "$(DAEMON_SRCS)" ]; then \
		$(CC) $(CFLAGS_OPT) $(XCB_CFLAGS) $^ -o $@ $(XCB_LIBS) -lrt; \
	else \
		echo "Phase 0 placeholder: daemon sources not yet implemented"; \
	fi

$(BUILD_DIR)/libqwm.a: $(CORE_SRCS) $(SYS_SRCS) $(CLIENT_SRCS) | $(BUILD_DIR)
	@if [ -n "$(CLIENT_SRCS)" ]; then \
		mkdir -p $(BUILD_DIR)/client_objs; \
		for f in $^; do \
			$(CC) $(CFLAGS_OPT) -c "$$f" -o "$(BUILD_DIR)/client_objs/$$(basename $$f .c).o"; \
		done; \
		$(AR) rcs $@ $(BUILD_DIR)/client_objs/*.o; \
	else \
		echo "Phase 0 placeholder: client sources not yet implemented"; \
	fi

$(BUILD_DIR)/qwm: $(CLI_SRCS) $(BUILD_DIR)/libqwm.a | $(BUILD_DIR)
	@if [ -n "$(CLI_SRCS)" ]; then \
		$(CC) $(CFLAGS_OPT) $(CLI_SRCS) $(BUILD_DIR)/libqwm.a -o $@ -lrt; \
	else \
		echo "Phase 0 placeholder: CLI sources not yet implemented"; \
	fi

phase0:
	chmod +x verify/phase0/run_phase0.sh scripts/check.sh
	./scripts/check.sh phase0

static-check:
	@if [ -n "$(CORE_SRCS)$(SYS_SRCS)$(X11_SRCS)$(EXT_SRCS)$(DAEMON_SRCS)$(CLIENT_SRCS)$(CLI_SRCS)" ]; then \
		mkdir -p $(BUILD_DIR)/static; \
		for f in $(CORE_SRCS) $(SYS_SRCS) $(X11_SRCS) $(EXT_SRCS) $(DAEMON_SRCS) $(CLIENT_SRCS) $(CLI_SRCS); do \
			$(CC) $(CFLAGS_BASE) $(XCB_CFLAGS) -O1 -fanalyzer -fsyntax-only "$$f"; \
		done; \
		cppcheck --enable=warning,performance,portability --error-exitcode=1 --std=c17 -I include -I src --quiet \
			$(CORE_SRCS) $(SYS_SRCS) $(X11_SRCS) $(EXT_SRCS) $(DAEMON_SRCS) $(CLIENT_SRCS) $(CLI_SRCS); \
		echo "PASS: static-check (GCC -fanalyzer + cppcheck)"; \
	else \
		echo "No product sources yet."; \
	fi

test-unit:
	@if [ -f tests/unit/run_unit.sh ]; then \
		bash tests/unit/run_unit.sh; \
	else \
		echo "No unit tests yet."; \
	fi

clean:
	rm -rf $(BUILD_DIR)
