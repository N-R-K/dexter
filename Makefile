CC ?= cc
CFLAGS ?= -O2
LDFLAGS ?= -s
WARNINGS = -std=c11 -Wall -Wextra -Wno-unused-function
PREFIX ?= /usr/local
DESTDIR ?=

TS_CFLAGS != pkg-config --cflags tree-sitter
TS_LIBS != pkg-config --libs tree-sitter

CPPFLAGS += $(TS_CFLAGS)
LDLIBS += $(TS_LIBS)

SRC != find src -name '*.c' -or -name '*.h' | grep -v -e 'main_.*' -e 'watcher_.*'

.PHONY: all clean install install-vim

all: dexter

# the grammars are dlopen'd at runtime, hence -ldl
dexter: src/main_posix.c src/watcher_inotify.c $(SRC)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) $(LDFLAGS) -o $@ src/main_posix.c $(LDLIBS) -ldl -pthread

install: dexter
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 dexter $(DESTDIR)$(PREFIX)/bin/dexter
	install -d $(DESTDIR)$(PREFIX)/share/man/man1
	install -m 644 etc/dexter.1 $(DESTDIR)$(PREFIX)/share/man/man1/dexter.1

# separate from install: the vim package dir has no PREFIX default, so it must be given explicitly
install-vim:
	@test -n "$(VIM_INSTALL_DIR)" || { echo "install-vim: VIM_INSTALL_DIR is unset or empty; name a start dir on 'packpath' (:echo &packpath), shaped <config>/pack/dexter/start/dexter" >&2; exit 1; }
	install -d $(VIM_INSTALL_DIR)/plugin $(VIM_INSTALL_DIR)/autoload $(VIM_INSTALL_DIR)/doc
	install -m 644 editors/vim/plugin/dexter.vim $(VIM_INSTALL_DIR)/plugin/dexter.vim
	install -m 644 editors/vim/autoload/dexter.vim $(VIM_INSTALL_DIR)/autoload/dexter.vim
	install -m 644 editors/vim/doc/dexter.txt $(VIM_INSTALL_DIR)/doc/dexter.txt

clean:
	rm -f dexter
