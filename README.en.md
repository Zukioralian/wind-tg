[Русский](README.md)

# wind-tg

A library for Telegram bots in Wind, through C FFI and `curl`.

## Dependencies

Builds for Linux x86_64 with glibc:

- Wind 4.0.0 (`wind`, `wndpkg`), `bubblewrap`, `binutils`
- `gcc`, `make`, `curl`

Check it with `make test`. The tests run offline and never talk to Telegram. For the native tests only, without the Wind toolchain, use `make test-native`.

## Build

```sh
make check
```

`make` builds the package into `.build/package`. To use it in another project, run this from that project's directory:

```sh
wndpkg install --offline --local ../wind-tg/.build/package
```

## What is inside

- `native/wind_tg.h`, `native/wind_tg.c` - long polling (`getUpdates`), sending and editing messages, `parse_mode`, inline and reply keyboards, `callback_query`, inline mode, payments, forum topics, file upload and download, reactions, polls, moderation and webhooks. Batched updates confirmed after handling, every update type with its raw JSON, retries on 429 and network failures, the offset saved to a file, helpers for `callback_data`. curl runs without a shell and the token never shows up in the process arguments.
- `bindings/wind.toml.in` - C function declarations for `use wind_tg`.

Function reference: [DOCS.md](DOCS.md).

> [!NOTE]
> Experimental project. It may not work reliably.
