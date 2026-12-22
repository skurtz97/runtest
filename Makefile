.POSIX:
.SUFFIXES:

CC = cc
ZCC = ibm-clang
CSTD = -std=c23
WARN = -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wconversion -Wpedantic -Werror
CPPFLAGS = -D_XOPEN_SOURCE=700
ZCPPFLAGS = -D_XOPEN_SOURCE=600 -D_POSIX_C_SOURCE=200809L -D_ALL_SOURCE -D_EXT -D_OPEN_SYS_FILE_EXT=1 -D_OPEN_SYS_EXT=1 -D_XPLATFORM_SOURCE
CFLAGS = $(CSTD) -O3 $(WARN)
SANFLAGS = -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS =
CLANG_FORMAT = clang-format
CLANG_TIDY = clang-tidy
PREFIX = /usr/local
BINDIR = $(PREFIX)/bin

.PHONY: all check asan format format-check tidy install clean

all: runtest

runtest: runtest.c
	@if uname -s | grep -q OS/390; then \
	    $(ZCC) $(ZCPPFLAGS) $(CSTD) -O3 -m64 $(WARN) \
	        -fzos-le-char-mode=ascii -o $@ runtest.c $(LDFLAGS); \
	else \
	    $(CC) $(CPPFLAGS) $(CFLAGS) -o $@ runtest.c $(LDFLAGS); \
	fi

runtest-asan: runtest.c
	$(CC) $(CPPFLAGS) $(CSTD) $(SANFLAGS) $(WARN) -o $@ runtest.c $(LDFLAGS)

check: runtest
	_BPXK_AUTOCVT=ON _TAG_REDIR_OUT=txt sh tests/self_test.sh ./runtest

asan: runtest-asan
	sh tests/self_test.sh ./runtest-asan

format:
	$(CLANG_FORMAT) -i runtest.c

format-check:
	$(CLANG_FORMAT) --dry-run --Werror runtest.c

tidy:
	$(CLANG_TIDY) runtest.c -- $(CPPFLAGS) $(CSTD) $(WARN)

install: runtest
	mkdir -p $(BINDIR)
	cp runtest $(BINDIR)/runtest

clean:
	rm -f runtest runtest-asan .runtest-failed build.ninja build.ninja.new .ninja_log .ninja_deps
