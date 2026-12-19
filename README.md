# wind-tg

Библиотека для телеграм-ботов на языке Wind через C-FFI и `curl`.

## Зависимости

- `wind`, `gcc`, `make`, `curl`

Проверка: `make test` (офлайн, без обращения к Telegram).

## Сборка

```sh
make
```

## Что внутри

- `native/wind_tg.h`, `native/wind_tg.c` - long-polling (`getUpdates`), отправка и редактирование сообщений, `parse_mode`, inline и reply-клавиатуры, `callback_query`, inline-режим, платежи, топики форумов, загрузка и скачивание файлов, реакции, опросы, модерация и webhook. Повторы при 429 и сетевых сбоях, сохранение offset в файл, хелперы для `callback_data`.
- `bindings/wind_tg.windbind` - привязки для `c.import <wind_tg>`.

Подробное описание функций: [DOCS.md](DOCS.md).

> [!NOTE]
> Экспериментальный проект, может работать не стабильно.
> created by gemini
