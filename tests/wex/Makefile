# SPDX-License-Identifier: GPL-2.0-only

CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2 -I.
LIBS = -lwayland-client -lrt -lxkbcommon

WAYLAND_SCANNER ?= wayland-scanner
WAYLAND_PROTOCOLS_DIR ?= /usr/share/wayland-protocols
TOP_PROTOCOLS_DIR ?= ../../protocols

PROTO_GEN_C = \
	xx-zones-v1-protocol.c \
	wex-window-v1-protocol.c \
	wlr-foreign-toplevel-management-unstable-v1-protocol.c \
	pointer-warp-v1-protocol.c \
	alpha-modifier-v1-protocol.c \
	xdg-shell-protocol.c \
	xdg-decoration-unstable-v1-protocol.c \
	wlr-virtual-pointer-unstable-v1-protocol.c \
	virtual-keyboard-unstable-v1-protocol.c \
	fractional-scale-v1-protocol.c \
	ext-session-lock-v1-protocol.c \
	xdg-toplevel-icon-v1-protocol.c

PROTO_GEN_H = \
	xx-zones-v1-client-protocol.h \
	wex-window-v1-client-protocol.h \
	wlr-foreign-toplevel-management-unstable-v1-client-protocol.h \
	pointer-warp-v1-client-protocol.h \
	alpha-modifier-v1-client-protocol.h \
	xdg-shell-client-protocol.h \
	xdg-decoration-unstable-v1-client-protocol.h \
	wlr-virtual-pointer-unstable-v1-client-protocol.h \
	virtual-keyboard-unstable-v1-client-protocol.h \
	fractional-scale-v1-client-protocol.h \
	ext-session-lock-v1-client-protocol.h \
	xdg-toplevel-icon-v1-client-protocol.h

PROTO_OBJS = $(PROTO_GEN_C:.c=.o)
COMMON_OBJS = shm-common.o $(PROTO_OBJS)

# only consent-client's
CONSENT_PROTO = input-method-unstable-v2 wlr-screencopy-unstable-v1 wlr-layer-shell-unstable-v1 text-input-unstable-v3 xdg-activation-v1
CONSENT_GEN_H = $(CONSENT_PROTO:=-client-protocol.h)
CONSENT_OBJS = $(CONSENT_PROTO:=-protocol.o)

TARGETS = zones-client stack-client alpha-client warp-client policy-client handle-client foreign-client corner-client frame-client surface-effects-client geometry-source-client scale-edge-client zone-cycles-client zone-orphan-client late-place-client shell-keys-client lock-drag-client consent-client icon-client

all: $(TARGETS)

$(TARGETS:=.o): shm-common.h

xx-zones-v1-client-protocol.h: $(TOP_PROTOCOLS_DIR)/xx-zones-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

xx-zones-v1-protocol.c: $(TOP_PROTOCOLS_DIR)/xx-zones-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

wex-window-v1-client-protocol.h: $(TOP_PROTOCOLS_DIR)/wex-window-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

wex-window-v1-protocol.c: $(TOP_PROTOCOLS_DIR)/wex-window-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

wlr-foreign-toplevel-management-unstable-v1-client-protocol.h: $(TOP_PROTOCOLS_DIR)/wlr-foreign-toplevel-management-unstable-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

wlr-foreign-toplevel-management-unstable-v1-protocol.c: $(TOP_PROTOCOLS_DIR)/wlr-foreign-toplevel-management-unstable-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

pointer-warp-v1-client-protocol.h: $(TOP_PROTOCOLS_DIR)/pointer-warp-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

pointer-warp-v1-protocol.c: $(TOP_PROTOCOLS_DIR)/pointer-warp-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

alpha-modifier-v1-client-protocol.h: $(WAYLAND_PROTOCOLS_DIR)/staging/alpha-modifier/alpha-modifier-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

alpha-modifier-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/staging/alpha-modifier/alpha-modifier-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

fractional-scale-v1-client-protocol.h: $(WAYLAND_PROTOCOLS_DIR)/staging/fractional-scale/fractional-scale-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

fractional-scale-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/staging/fractional-scale/fractional-scale-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

ext-session-lock-v1-client-protocol.h: $(WAYLAND_PROTOCOLS_DIR)/staging/ext-session-lock/ext-session-lock-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

ext-session-lock-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/staging/ext-session-lock/ext-session-lock-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

xdg-toplevel-icon-v1-client-protocol.h: $(WAYLAND_PROTOCOLS_DIR)/staging/xdg-toplevel-icon/xdg-toplevel-icon-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

xdg-toplevel-icon-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/staging/xdg-toplevel-icon/xdg-toplevel-icon-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

xdg-shell-client-protocol.h: $(WAYLAND_PROTOCOLS_DIR)/stable/xdg-shell/xdg-shell.xml
	$(WAYLAND_SCANNER) client-header $< $@

xdg-shell-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/stable/xdg-shell/xdg-shell.xml
	$(WAYLAND_SCANNER) private-code $< $@

xdg-decoration-unstable-v1-client-protocol.h: $(WAYLAND_PROTOCOLS_DIR)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

xdg-decoration-unstable-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

input-method-unstable-v2-client-protocol.h: $(TOP_PROTOCOLS_DIR)/input-method-unstable-v2.xml
	$(WAYLAND_SCANNER) client-header $< $@

input-method-unstable-v2-protocol.c: $(TOP_PROTOCOLS_DIR)/input-method-unstable-v2.xml
	$(WAYLAND_SCANNER) private-code $< $@

wlr-screencopy-unstable-v1-client-protocol.h: $(TOP_PROTOCOLS_DIR)/wlr-screencopy-unstable-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

wlr-screencopy-unstable-v1-protocol.c: $(TOP_PROTOCOLS_DIR)/wlr-screencopy-unstable-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

wlr-layer-shell-unstable-v1-client-protocol.h: $(TOP_PROTOCOLS_DIR)/wlr-layer-shell-unstable-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

wlr-layer-shell-unstable-v1-protocol.c: $(TOP_PROTOCOLS_DIR)/wlr-layer-shell-unstable-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

text-input-unstable-v3-client-protocol.h: $(WAYLAND_PROTOCOLS_DIR)/unstable/text-input/text-input-unstable-v3.xml
	$(WAYLAND_SCANNER) client-header $< $@

text-input-unstable-v3-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/unstable/text-input/text-input-unstable-v3.xml
	$(WAYLAND_SCANNER) private-code $< $@

xdg-activation-v1-client-protocol.h: $(WAYLAND_PROTOCOLS_DIR)/staging/xdg-activation/xdg-activation-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

xdg-activation-v1-protocol.c: $(WAYLAND_PROTOCOLS_DIR)/staging/xdg-activation/xdg-activation-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

shm-common.o: shm-common.c shm-common.h $(PROTO_GEN_H)
	$(CC) $(CFLAGS) -c $< -o $@

%.o: %.c shm-common.h $(PROTO_GEN_H)
	$(CC) $(CFLAGS) -c $< -o $@

zone-orphan-client: zone-orphan-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

late-place-client: late-place-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

zone-cycles-client: zone-cycles-client.o xx-zones-v1-protocol.o xdg-shell-protocol.o
	$(CC) $(CFLAGS) -o $@ $^ -lwayland-client

zones-client: zones-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

stack-client: stack-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

icon-client: icon-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

handle-client: handle-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -Wno-unused-parameter -o $@ $^ $(LIBS)

foreign-client: foreign-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS) -lxcb-icccm -lxcb

alpha-client: alpha-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

wlr-virtual-pointer-unstable-v1-client-protocol.h: $(TOP_PROTOCOLS_DIR)/wlr-virtual-pointer-unstable-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

wlr-virtual-pointer-unstable-v1-protocol.c: $(TOP_PROTOCOLS_DIR)/wlr-virtual-pointer-unstable-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

virtual-keyboard-unstable-v1-client-protocol.h: $(TOP_PROTOCOLS_DIR)/virtual-keyboard-unstable-v1.xml
	$(WAYLAND_SCANNER) client-header $< $@

virtual-keyboard-unstable-v1-protocol.c: $(TOP_PROTOCOLS_DIR)/virtual-keyboard-unstable-v1.xml
	$(WAYLAND_SCANNER) private-code $< $@

warp-client: warp-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

lock-drag-client: lock-drag-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

policy-client: policy-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

corner-client: corner-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

frame-client: frame-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

surface-effects-client: surface-effects-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

geometry-source-client: geometry-source-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

scale-edge-client: scale-edge-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

shell-keys-client: shell-keys-client.o $(COMMON_OBJS)
	$(CC) $(CFLAGS) -Wno-unused-parameter -o $@ $^ $(LIBS)

consent-client.o: $(CONSENT_GEN_H)

consent-client: consent-client.o $(COMMON_OBJS) $(CONSENT_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

clean:
	rm -f $(TARGETS) *.o $(PROTO_GEN_C) $(PROTO_GEN_H) $(CONSENT_GEN_H) $(CONSENT_PROTO:=-protocol.c)

.PHONY: all clean
