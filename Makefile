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

.PHONY: all clean install install-vim

all: dexter

dexter: src/main_posix.c src/dexter.h $(wildcard src/*.c)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS) $(LDFLAGS) -o $@ src/main_posix.c $(LDLIBS)

install: dexter
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 dexter $(DESTDIR)$(PREFIX)/bin/dexter

# separate from install: the vim package dir has no PREFIX default, so it must be given explicitly
install-vim:
	@test -n "$(VIM_INSTALL_DIR)" || { echo "install-vim: VIM_INSTALL_DIR is unset or empty; e.g. make install-vim VIM_INSTALL_DIR=$$HOME/.config/vim/pack/dexter/start/dexter" >&2; exit 1; }
	install -d $(VIM_INSTALL_DIR)/plugin $(VIM_INSTALL_DIR)/autoload
	install -m 644 editors/vim/plugin/dexter.vim $(VIM_INSTALL_DIR)/plugin/dexter.vim
	install -m 644 editors/vim/autoload/dexter.vim $(VIM_INSTALL_DIR)/autoload/dexter.vim

clean:
	rm -f dexter
