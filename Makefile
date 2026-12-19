CFLAGS ?= -O2 -Wall -Wextra

.PHONY: all test clean
all: .build/libwind_tg.a

.build/libwind_tg.a: .build/wind_tg.o
	$(AR) rcs $@ $^

.build/wind_tg.o: native/wind_tg.c native/wind_tg.h
	@mkdir -p .build
	$(CC) $(CFLAGS) -c $< -o $@

.build/test_tg: tests/test_tg.c .build/libwind_tg.a
	$(CC) $(CFLAGS) -Inative $< .build/libwind_tg.a -o $@

test: .build/test_tg
	./.build/test_tg

clean:
	rm -rf .build
