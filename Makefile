CFLAGS ?= -O2 -Wall -Wextra

.PHONY: all clean
all: .build/libwind_tg.a

.build/libwind_tg.a: .build/wind_tg.o
	$(AR) rcs $@ $^

.build/wind_tg.o: native/wind_tg.c native/wind_tg.h
	@mkdir -p .build
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -rf .build
