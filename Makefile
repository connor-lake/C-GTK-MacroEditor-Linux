PKGS     := gtk4 libevdev
X11_PKGS := x11

HAVE_X11 := $(shell pkg-config --exists $(X11_PKGS) && echo yes)

CC      ?= cc
CFLAGS  ?= -O2 -g
WARNFLAGS := -Wall -Wextra -Wno-deprecated-declarations
PREFIX  ?= /usr/local

CPPFLAGS += $(shell pkg-config --cflags $(PKGS))
LIBS     += $(shell pkg-config --libs $(PKGS))

ifeq ($(HAVE_X11),yes)
CPPFLAGS += $(shell pkg-config --cflags $(X11_PKGS))
CFLAGS   += -DHAVE_X11
LIBS     += $(shell pkg-config --libs $(X11_PKGS))
endif

APP := macros

.PHONY: all clean install uninstall

all: $(APP)

$(APP): macros.c
	@pkg-config --exists $(PKGS) || { echo "Missing dependencies: $(PKGS)" >&2; exit 1; }
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNFLAGS) $< -o $@ $(LDFLAGS) $(LIBS) -pthread

install: $(APP)
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 $(APP) $(DESTDIR)$(PREFIX)/bin/$(APP)

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(APP)

clean:
	rm -f $(APP)