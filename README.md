[English](README.en.md)

# wind-tg

Библиотека для телеграм-ботов на языке Wind через C-FFI и `curl`.

## Зависимости

Сборка для Linux x86_64 с glibc:

- Wind 4.1.0 (`wind`, `wndpkg`), `bubblewrap`, `binutils`
- `gcc`, `make`, `curl`

Проверка: `make test` (офлайн, без обращения к Telegram). Только нативные тесты, без тулчейна Wind: `make test-native`.

## Сборка

```sh
make check
```

`make` собирает пакет в `.build/package`. Чтобы подключить его к другому проекту, выполни из каталога того проекта:

```sh
wndpkg install --offline --local ../wind-tg/.build/package
```

## Что внутри

- `native/wind_tg.h`, `native/wind_tg.c` - long-polling (`getUpdates`), отправка и редактирование сообщений, `parse_mode`, inline и reply-клавиатуры, `callback_query`, inline-режим, платежи, топики форумов, загрузка и скачивание файлов, реакции, опросы, модерация и webhook. Пачки обновлений с подтверждением после обработки, все типы обновлений с сырым JSON, повторы при 429 и сетевых сбоях, сохранение offset в файл, хелперы для `callback_data`. curl работает без shell, токен не виден в аргументах процесса.
- `bindings/wind.toml.in` - описание C-функций для `use wind_tg`.

Подробное описание функций: [DOCS.md](DOCS.md).

> [!NOTE]
> Экспериментальный проект, может работать не стабильно.
