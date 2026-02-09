# cpqIde-agentx-preload Makefile
#
# Targets:
#   make
#   make install
#   make uninstall
#
# install/uninstall:
# - Installs the LD_PRELOAD .so to $(DESTDIR)$(LIBDIR)/
# - Installs a systemd drop-in to set LD_PRELOAD for cpqIde.service
# - daemon-reload + restart cpqIde.service (unless NO_RESTART=1)
#
# Build flags:
#   DEBUG_ENABLE=1  -> logs old/new when patched
#   DRYRUN=1       -> logs only, does not modify bytes
#   SUBTRACT_AMOUNT=25 (default) -> subtraction amount

CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -fPIC
LDFLAGS ?= -shared -pthread -ldl

# Compile-time configuration (can be overridden by env or make VAR=)
DEBUG_ENABLE ?= 0
DRYRUN ?= 0
SUBTRACT_AMOUNT ?= 25

# Install paths
PREFIX ?= /usr/local
LIBDIR ?= $(PREFIX)/lib/cpqIde-agentx-preload
SONAME ?= libagentx_preload.so

# systemd
UNIT ?= cpqIde.service
DROPIN_DIR ?= /etc/systemd/system/$(UNIT).d
DROPIN_FILE ?= $(DROPIN_DIR)/10-agentx-preload.conf

SRC := src/agentx_preload.c
OUT := $(SONAME)

DEFS := -DDEBUG_ENABLE=$(DEBUG_ENABLE) -DDRYRUN=$(DRYRUN) -DSUBTRACT_AMOUNT=$(SUBTRACT_AMOUNT)

.PHONY: all clean install uninstall show-config

all: $(OUT)

show-config:
	@echo "DEBUG_ENABLE=$(DEBUG_ENABLE)"
	@echo "DRYRUN=$(DRYRUN)"
	@echo "SUBTRACT_AMOUNT=$(SUBTRACT_AMOUNT)"
	@echo "PREFIX=$(PREFIX)"
	@echo "LIBDIR=$(LIBDIR)"
	@echo "UNIT=$(UNIT)"
	@echo "DROPIN_FILE=$(DROPIN_FILE)"

$(OUT): $(SRC)
	$(CC) $(CFLAGS) $(DEFS) $(LDFLAGS) -o $@ $<

clean:
	rm -f $(OUT)

install: $(OUT)
	install -d "$(DESTDIR)$(LIBDIR)"
	install -m 0644 "$(OUT)" "$(DESTDIR)$(LIBDIR)/$(SONAME)"
	install -d "$(DESTDIR)$(DROPIN_DIR)"
	# Note: LD_PRELOAD path uses $(LIBDIR), not $(DESTDIR)$(LIBDIR),
	# because this is the runtime path on the target system.
	@printf "%s\n" \
		"[Service]" \
		"Environment=LD_PRELOAD=$(LIBDIR)/$(SONAME)" \
		> "$(DESTDIR)$(DROPIN_FILE)"
	@if [ -z "$(DESTDIR)" ]; then \
		systemctl daemon-reload; \
		if [ "$(NO_RESTART)" != "1" ]; then systemctl restart "$(UNIT)"; fi; \
	fi

uninstall:
	rm -f "$(DESTDIR)$(LIBDIR)/$(SONAME)"
	-rmdir --ignore-fail-on-non-empty "$(DESTDIR)$(LIBDIR)" 2>/dev/null || true
	rm -f "$(DESTDIR)$(DROPIN_FILE)"
	-rmdir --ignore-fail-on-non-empty "$(DESTDIR)$(DROPIN_DIR)" 2>/dev/null || true
	@if [ -z "$(DESTDIR)" ]; then \
		systemctl daemon-reload; \
		if [ "$(NO_RESTART)" != "1" ]; then systemctl restart "$(UNIT)"; fi; \
	fi
