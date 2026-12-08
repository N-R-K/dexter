CC ?= cc
CFLAGS ?= -O2
WARNINGS = -std=c11 -Wall -Wextra -Wno-unused-function
PREFIX ?= /usr/local
DESTDIR ?=

.PHONY: all clean install

all: dexter

dexter: src/main_posix.c $(wildcard src/*.c)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) $(LDFLAGS) -o $@ src/main_posix.c $(LDLIBS)

install: dexter
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 dexter $(DESTDIR)$(PREFIX)/bin/dexter

clean:
	rm -f dexter
