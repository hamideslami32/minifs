CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -Wall -Wextra -std=gnu11 $(shell pkg-config --cflags fuse3)
LDLIBS  += $(shell pkg-config --libs fuse3) -lpthread

minifs: src/minifs.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

# Same code built with AddressSanitizer; useful when hunting memory bugs.
debug: src/minifs.c
	$(CC) -O0 -g -fsanitize=address,undefined -Wall -Wextra -std=gnu11 \
		$(shell pkg-config --cflags fuse3) -o minifs $< $(LDLIBS)

test: minifs
	bash tests/run_tests.sh

clean:
	rm -f minifs

.PHONY: debug test clean
