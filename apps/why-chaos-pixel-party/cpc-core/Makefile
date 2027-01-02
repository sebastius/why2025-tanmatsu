CC     ?= cc
CFLAGS ?= -std=c99 -O2 -Wall -Wextra -Werror -Wno-unused-parameter
SRC    := src/cpc_crypto.c src/cpc_canvas.c src/cpc_discovery.c

# Stack guard (CPP 0.2.1): no core function may use more than this many bytes of stack. The core also runs in
# the NimBLE host task (4 KB stack) on the badge; the largest function today uses under 500 bytes. The same limit
# is enforced in the ESP-IDF build (CMakeLists.txt).
STACK_LIMIT := 2048
STACKFLAGS  := -Werror=frame-larger-than=$(STACK_LIMIT)

.PHONY: test asan stack clean
test: build/test_core stack
	./build/test_core

build/test_core: $(SRC) tests/test_core.c include/cpc/cpc.h
	@mkdir -p build
	$(CC) $(CFLAGS) $(STACKFLAGS) -Iinclude -c src/cpc_crypto.c -o build/cpc_crypto.o
	$(CC) $(CFLAGS) $(STACKFLAGS) -Iinclude -c src/cpc_canvas.c -o build/cpc_canvas.o
	$(CC) $(CFLAGS) $(STACKFLAGS) -Iinclude -c src/cpc_discovery.c -o build/cpc_discovery.o
	$(CC) $(CFLAGS) -Iinclude build/cpc_crypto.o build/cpc_canvas.o build/cpc_discovery.o tests/test_core.c -o $@

# Persistence in a thread with the badge's 16 KB main-task stack (tests/test_stack.c)
stack: build/test_stack
	./build/test_stack

build/test_stack: $(SRC) tests/test_stack.c include/cpc/cpc.h
	@mkdir -p build
	$(CC) $(CFLAGS) $(STACKFLAGS) -Iinclude $(SRC) tests/test_stack.c -lpthread -o $@

asan:
	@mkdir -p build
	$(CC) -std=c99 -g -O1 -Wall -Wextra -fsanitize=address,undefined -fno-omit-frame-pointer -Iinclude $(SRC) tests/test_core.c -o build/test_asan
	./build/test_asan

clean:
	rm -rf build
