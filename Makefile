CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra -Wpedantic -Iinclude -pthread
LDFLAGS += -pthread
BUILD   := build

.PHONY: all test test-ubsan test-tsan test-preload bench clean

all: $(BUILD)/libsegalloc.a $(BUILD)/libsegalloc.so $(BUILD)/test_segalloc $(BUILD)/bench

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/segalloc.o: src/segalloc.c include/segalloc.h | $(BUILD)
	$(CC) $(CFLAGS) -fPIC -c $< -o $@

$(BUILD)/preload.o: src/preload.c include/segalloc.h | $(BUILD)
	$(CC) $(CFLAGS) -fPIC -c $< -o $@

$(BUILD)/libsegalloc.a: $(BUILD)/segalloc.o
	ar rcs $@ $^

$(BUILD)/libsegalloc.so: $(BUILD)/segalloc.o $(BUILD)/preload.o
	$(CC) -shared $^ -o $@ $(LDFLAGS)

$(BUILD)/test_segalloc: tests/test_segalloc.c $(BUILD)/libsegalloc.a
	$(CC) $(CFLAGS) $< $(BUILD)/libsegalloc.a -o $@ $(LDFLAGS)

$(BUILD)/bench: bench/bench.c $(BUILD)/libsegalloc.a
	$(CC) $(CFLAGS) -O3 $< $(BUILD)/libsegalloc.a -o $@ $(LDFLAGS)

test: $(BUILD)/test_segalloc
	./$(BUILD)/test_segalloc

# Sanitizer builds compile the allocator and the tests together.
test-ubsan: | $(BUILD)
	$(CC) $(CFLAGS) -O1 -fsanitize=undefined -fno-sanitize-recover=all \
		src/segalloc.c tests/test_segalloc.c -o $(BUILD)/test_ubsan $(LDFLAGS)
	./$(BUILD)/test_ubsan

test-tsan: | $(BUILD)
	$(CC) $(CFLAGS) -O1 -fsanitize=thread src/segalloc.c tests/test_segalloc.c \
		-o $(BUILD)/test_tsan $(LDFLAGS)
	TSAN_OPTIONS=halt_on_error=1 setarch $$(uname -m) -R ./$(BUILD)/test_tsan

test-preload: $(BUILD)/libsegalloc.so
	./tests/preload_smoke.sh $(BUILD)/libsegalloc.so

bench: $(BUILD)/bench
	./$(BUILD)/bench

clean:
	rm -rf $(BUILD)
