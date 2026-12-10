CC ?= cc
CFLAGS ?= -O2
WARNINGS = -std=c11 -Wall -Wextra -Wno-unused-function
PREFIX ?= /usr/local
DESTDIR ?=

# the grammars are dlopen'd at runtime, hence -ldl
TS_CFLAGS = $(shell pkg-config --cflags tree-sitter 2>/dev/null)
TS_LIBS = $(shell pkg-config --libs tree-sitter 2>/dev/null) -ldl -pthread

CPPFLAGS += $(TS_CFLAGS)
LDLIBS += $(TS_LIBS)

.PHONY: all clean install

all: dexter

dexter: src/main_posix.c $(wildcard src/*.c)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) $(LDFLAGS) -o $@ src/main_posix.c $(LDLIBS)

install: dexter
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 dexter $(DESTDIR)$(PREFIX)/bin/dexter

clean:
	rm -f dexter
