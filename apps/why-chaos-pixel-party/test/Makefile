# Desktop tests for the badge app's portable parts. No warning is suppressed.
CFLAGS ?= -std=gnu99 -O2 -Wall -Wextra -Werror -Wformat-truncation=2 -Wformat-overflow=2
INC    := -I../main -I../../cpc-core/include
SRC    := test_edit.c ../main/edit.c ../../cpc-core/src/cpc_canvas.c ../../cpc-core/src/cpc_crypto.c
BTSRC  := test_btstate.c ../main/btstate.c

.PHONY: test
test:
	@mkdir -p build
	$(CC) $(CFLAGS) $(INC) $(SRC) -o build/test_edit
	./build/test_edit
	$(CC) -std=gnu99 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined $(INC) $(SRC) -o build/test_edit_asan
	./build/test_edit_asan
	$(CC) $(CFLAGS) $(INC) $(BTSRC) -o build/test_btstate
	./build/test_btstate
	$(CC) -std=gnu99 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined $(INC) $(BTSRC) -o build/test_btstate_asan
	./build/test_btstate_asan
