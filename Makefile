# mini-ftl — make 한 방으로 끝나게. CMake 안 쓴다.
CC      := gcc
CFLAGS  := -std=c11 -Wall -Wextra -Werror -O2 -g
LDFLAGS := -lm

HDRS := nand.h ftl.h workload.h

.PHONY: all test run clean
all: ftl_sim test_nand test_ftl

ftl_sim: nand.o ftl.o workload.o main.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

test_nand: nand.o test_nand.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

test_ftl: nand.o ftl.o test_ftl.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

%.o: %.c $(HDRS)
	$(CC) $(CFLAGS) -c -o $@ $<

test: test_nand test_ftl
	./test_nand
	@echo
	./test_ftl

run: ftl_sim
	./ftl_sim

clean:
	rm -f *.o test_nand test_ftl ftl_sim
