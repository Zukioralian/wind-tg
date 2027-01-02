WIND ?= $(if $(wildcard ../bin/wind),../bin/wind,wind)
WNDPKG ?= $(if $(wildcard ../bin/wndpkg),../bin/wndpkg,wndpkg)
CFLAGS ?= -O2 -Wall -Wextra
LDLIBS ?= -lcurl -lcrypto -lm

.PHONY: all package check clean test test-native
all: package

package: .build/package/wind.toml

.build/package/wind.toml: bindings/wind.toml.in .build/libwind_tg.a native/wind_tg.h
	mkdir -p .build/package/include .build/package/lib
	cp native/wind_tg.h .build/package/include/
	cp .build/libwind_tg.a .build/package/lib/
	sed "s/@SHA256@/$$(sha256sum .build/libwind_tg.a | cut -d' ' -f1)/" $< > $@

wind.lock: .build/package/wind.toml
	@mkdir -p .build/env
	# Keep wndpkg from resolving the previous lock in the parent project.
	@touch .build/env/wind.toml
	@rm -f .build/env/wind.lock
	cd .build/env && $(if $(findstring /,$(WNDPKG)),$(abspath $(WNDPKG)),$(WNDPKG)) install --offline --local ../package
	mv .build/env/wind.lock $@

check: wind.lock
	$(WIND) check check.wnd
	for f in examples/*.wnd; do $(WIND) check $$f || exit 1; done

.build/libwind_tg.a: .build/wind_tg.o
	$(AR) rcs $@ $^

.build/wind_tg.o: native/wind_tg.c native/wind_tg.h
	@mkdir -p .build
	$(CC) $(CFLAGS) -c $< -o $@

.build/test_tg: tests/test_tg.c .build/libwind_tg.a
	$(CC) $(CFLAGS) -Inative $< .build/libwind_tg.a $(LDFLAGS) $(LDLIBS) -o $@

test: wind.lock .build/test_tg
	$(WIND) run check.wnd
	./.build/test_tg

.build/webhook_client: tests/webhook_client.c .build/libwind_tg.a
	$(CC) $(CFLAGS) -Inative $< .build/libwind_tg.a $(LDFLAGS) $(LDLIBS) -o $@

# Native tests only: no Wind toolchain, no network beyond 127.0.0.1.
.build/transport_client: tests/transport_client.c .build/libwind_tg.a
	$(CC) $(CFLAGS) -Inative $< .build/libwind_tg.a $(LDFLAGS) $(LDLIBS) -o $@

.build/poll_client: tests/poll_client.c .build/libwind_tg.a
	$(CC) $(CFLAGS) -Inative $< .build/libwind_tg.a $(LDFLAGS) $(LDLIBS) -o $@

test-native: .build/test_tg .build/transport_client .build/poll_client .build/webhook_client
	./.build/test_tg
	python3 tests/test_transport.py ./.build/transport_client
	python3 tests/test_poll.py ./.build/poll_client
	python3 tests/test_webhook.py ./.build/webhook_client

clean:
	rm -rf .build wind.lock wind.lock.guard
