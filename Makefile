CC       := cc
CFLAGS   := -std=c11 -O2 -Wall -Wextra -Werror -g
SANFLAGS := -std=c11 -O1 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-omit-frame-pointer

PREFIX   ?= /usr/local

SRCS := src/util.c src/ast.c src/diff.c src/patch.c src/rename.c src/merge.c src/multi.c src/mergedir.c src/walk.c src/git.c src/show.c src/main.c
HDRS := src/util.h src/ast.h src/diff.h src/patch.h src/rename.h src/merge.h src/multi.h src/mergedir.h src/walk.h src/git.h src/show.h

.PHONY: all san install clean

all: mvdiff git-merge-mvdiff

mvdiff: $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) -o $@ $(SRCS)

git-merge-mvdiff: mvdiff
	ln -sf mvdiff $@

san: $(SRCS) $(HDRS)
	$(CC) $(SANFLAGS) -o mvdiff-san $(SRCS)

install: mvdiff man/mvdiff.1
	install -d $(PREFIX)/bin $(PREFIX)/share/man/man1
	install -m 755 mvdiff $(PREFIX)/bin/mvdiff
	ln -sf mvdiff $(PREFIX)/bin/git-merge-mvdiff
	install -m 644 man/mvdiff.1 $(PREFIX)/share/man/man1/mvdiff.1

clean:
	rm -f mvdiff mvdiff-san git-merge-mvdiff
	rm -rf *.dSYM
