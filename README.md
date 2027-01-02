[English](README.en.md)

# wind-tg

Библиотека для телеграм-ботов на языке Wind через C-FFI и libcurl.

## Зависимости

Сборка для Linux x86_64 с glibc:

- Wind 4.1.0 (`wind`, `wndpkg`), `bubblewrap`, `binutils`
- `gcc`, `make`, заголовки libcurl и OpenSSL (`libcurl4-openssl-dev`, `libssl-dev` в Debian и Ubuntu)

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

- `native/wind_tg.h`, `native/wind_tg.c` - long-polling (`getUpdates`), отправка и редактирование сообщений, `parse_mode`, inline и reply-клавиатуры, `callback_query`, inline-режим, платежи, топики форумов, загрузка и скачивание файлов, реакции, опросы, модерация и webhook. Пачки обновлений с подтверждением после обработки, все типы обновлений с сырым JSON, повторы при 429 и сетевых сбоях, сохранение offset в файл, хелперы для `callback_data`. Транспорт на libcurl с одним долгоживущим handle: соединение с `api.telegram.org` переиспользуется между запросами, дочерних процессов нет, токен не виден в аргументах процесса. Есть альбомы `sendMediaGroup`, редактирование медиа, ответы с цитатой, пересылка пачкой, приёмник webhook с проверкой секретного токена и проверка подписи WebApp initData.
- `bindings/wind.toml.in` - описание C-функций для `use wind_tg`.

Подробное описание функций: [DOCS.md](DOCS.md). Примеры на чистом Wind лежат в `examples/`: эхо-бот на polling, бот на webhook, проверка initData. `make check` проверяет и их.

> [!NOTE]
> Экспериментальный проект, может работать не стабильно.
