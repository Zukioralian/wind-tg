# Документация wind-tg

Подключение в `.wnd`:

```wind
use wind_tg
```

## Инициализация и опрос

- `wtg_init(token)` - задать токен бота.
- `wtg_set_parse_mode(mode)` - режим разметки (`"HTML"`, `"Markdown"`, `""`).
- `wtg_poll(timeout_sec) -> int` - получить следующее обновление (`1` если есть, `0` если пусто или запрос не удался; текст ошибки в `wtg_last_error()`). Один запрос забирает пачку обновлений (по умолчанию до 100), дальше `wtg_poll` отдаёт их из памяти по одному. Доставляются все типы обновлений, а не только сообщения.
- `wtg_ack()` - подтвердить обработанные обновления. Пока подтверждения нет, сохранённый offset не двигается и после перезапуска обновления придут снова. Внутри одного процесса повторов нет: уже отданные обновления второй раз не запрашиваются.
- `wtg_set_auto_ack(on)` - подтверждать каждое обновление сразу при получении, как раньше. По умолчанию выключено.
- `wtg_set_poll_limit(n)` - размер пачки `getUpdates`, от 1 до 100.
- `wtg_set_allowed_updates(csv) -> int` - фильтр типов через запятую, например `"message,callback_query"`. Пустая строка или NULL снимают фильтр. `0` значит, что в списке есть плохое имя типа.
- `wtg_pending() -> int` - сколько обновлений уже забрано и ждёт в памяти.
- `wtg_set_retries(n)` / `wtg_get_retries() -> int` - сколько раз повторять запрос при 429 (`retry_after`) и сетевых сбоях соединения (коды libcurl 6, 7, 28, 52, 56). По умолчанию 2, пауза берётся из `retry_after` или растёт как 1, 2, 4 секунды, максимум 60.
- `wtg_state_file(path)` - включить сохранение offset в файл и сразу подгрузить его. Пустой путь или NULL - стандартное место: `$XDG_STATE_HOME/wind-tg/offset`, иначе `~/.local/state/wind-tg/offset`. Offset пишется туда при `wtg_ack()` (или сразу при получении, если включён `wtg_set_auto_ack(1)`), так что после перезапуска подтверждённые обновления не придут повторно, а неподтверждённые придут.
- `wtg_save_offset()`, `wtg_offset() -> int`, `wtg_offset_str() -> str`, `wtg_set_offset(n)` - ручное управление позицией опроса. Если позиция больше 2147483647, `wtg_offset()` возвращает `-1`. Для полного значения используй `wtg_offset_str()`.
- `wtg_last_error() -> str` - текст последней ошибки API.
- `wtg_get_me() -> str` - JSON с данными бота.

## Данные текущего обновления

- `wtg_update_type() -> str` - тип обновления: `message`, `callback_query`, `poll_answer` и так далее. Если у обновления нет полезной нагрузки, тут `unknown`.
- `wtg_update_raw() -> str` - всё обновление как JSON. Для типов, у которых нет отдельных геттеров, данные берутся отсюда.
- `wtg_update_id() -> int` - `update_id` текущего обновления, `-1` при переполнении int.

- `wtg_chat_id() -> str`, `wtg_user_id() -> str`, `wtg_msg_id() -> str`
- `wtg_text() -> str`, `wtg_username() -> str`, `wtg_first_name() -> str`, `wtg_chat_type() -> str`
- `wtg_file_id() -> str` - `file_id` вложенного медиа.
- `wtg_is_callback() -> int`, `wtg_callback_data() -> str`, `wtg_answer_callback(text) -> int`
- `wtg_cb_action() -> str` и `wtg_cb_payload() -> str` - `callback_data` вида `"action:payload"` разбивается по первому двоеточию, без двоеточия вся строка попадает в action. Хелпер для кнопок:
  ```wind
  tg.wtg_kb_add("Купить", tg.wtg_cb_make("buy", "42"))
  ...
  if tg.wtg_cb_action() == "buy" { ... }
  ```
- `wtg_cb_make(action, payload) -> str` - собрать `callback_data`; если в action есть `:`, возвращает пустую строку.
- `wtg_is_inline() -> int`, `wtg_inline_query() -> str`, `wtg_answer_inline(title, text) -> int`
- `wtg_is_pre_checkout() -> int`, `wtg_answer_pre_checkout(ok) -> int`

## Сообщения и медиа

- `wtg_send(chat_id, text)`, `wtg_reply(text)`, `wtg_reply_to(chat_id, msg_id, text)`
- `wtg_edit(chat_id, msg_id, text)`, `wtg_edit_caption(chat_id, msg_id, caption)`, `wtg_edit_kb(chat_id, msg_id)`
- `wtg_delete(chat_id, msg_id)`, `wtg_forward(chat_id, from_chat_id, msg_id)`, `wtg_copy_message(chat_id, from_chat_id, msg_id)`
- `wtg_send_photo(chat_id, photo, caption)`, `wtg_send_photo_file(chat_id, path, caption)`
- `wtg_send_document(chat_id, doc, caption)`, `wtg_send_document_file(chat_id, path, caption)`
- `wtg_send_audio(chat_id, audio, caption)`, `wtg_send_audio_file(chat_id, path, caption)`
- `wtg_send_video(chat_id, video, caption)`, `wtg_send_video_file(chat_id, path, caption)`
- `wtg_send_voice(chat_id, voice, caption)`, `wtg_send_voice_file(chat_id, path, caption)`
- `wtg_send_animation(chat_id, anim, caption)`, `wtg_send_video_note(chat_id, video_note)`, `wtg_send_sticker(chat_id, sticker)`
- `wtg_download_file(file_id, save_path) -> int`

## Клавиатуры

- Inline: `wtg_kb_clear()`, `wtg_kb_add(text, cb_data)`, `wtg_kb_add_url(text, url)`, `wtg_kb_row()`, `wtg_send_kb(chat_id, text)`, `wtg_reply_kb(text)`
- Reply: `wtg_rkb_clear()`, `wtg_rkb_add(text)`, `wtg_rkb_row()`, `wtg_send_rkb(chat_id, text)`, `wtg_reply_kb_remove(chat_id, text)`
- `wtg_kb_overflow() -> int` - `1`, если клавиатура не влезла в буфер сборщика и часть кнопок не добавилась. Отправка такой клавиатуры вернёт `0`, обрезанный JSON в запрос не уйдёт.

## Чат, опросы, топики и webhook

- `wtg_action(chat_id, action)`, `wtg_react(chat_id, msg_id, emoji)`, `wtg_delete_reactions(chat_id, msg_id)`
- `wtg_send_dice(chat_id, emoji)`, `wtg_send_location(chat_id, lat, lon)`, `wtg_send_contact(chat_id, phone, first_name)`, `wtg_send_venue(chat_id, lat, lon, title, address)`
- `wtg_send_poll(chat_id, question, opt1, opt2)`, `wtg_stop_poll(chat_id, msg_id)`
- `wtg_pin(chat_id, msg_id)`, `wtg_unpin(chat_id, msg_id)`, `wtg_ban(chat_id, user_id)`, `wtg_unban(chat_id, user_id)`, `wtg_restrict_user(chat_id, user_id, can_send)`, `wtg_promote_user(chat_id, user_id, can_manage)`
- `wtg_leave_chat(chat_id)`, `wtg_set_chat_title(chat_id, title)`, `wtg_set_chat_description(chat_id, desc)`, `wtg_get_chat_member_count(chat_id) -> int`, `wtg_export_invite_link(chat_id) -> str`
- `wtg_get_chat(chat_id) -> str`, `wtg_get_chat_admins(chat_id) -> str`, `wtg_get_chat_member(chat_id, user_id) -> str`, `wtg_get_user_photos(user_id) -> str`, `wtg_get_updates_count() -> int`
- `wtg_create_topic(chat_id, name) -> int`, `wtg_send_topic(chat_id, thread_id, text)`
- `wtg_send_invoice(chat_id, title, desc, payload, provider_token, currency, amount_cents)`
- `wtg_set_command(cmd, desc)`, `wtg_clear_commands()`
- `wtg_set_webhook(url)`, `wtg_delete_webhook()`, `wtg_delete_webhook_pending(drop_pending)`, `wtg_get_webhook_info() -> str`

## Заметки

- `chat_id`, `msg_id`, `user_id` и `thread_id` передаются строками, но обязаны быть числами: в запрос они уходят как JSON-числа. Что-то вроде `"@channel"` или `"42, ..."` отклоняется до запроса, причина в `wtg_last_error()`.
- Транспорт на libcurl, без дочерних процессов. Один handle живёт весь процесс, соединение переиспользуется между запросами. Токен и текст сообщений не попадают в аргументы процесса.
- Потоки: в биндингах почти все функции объявлены `serialized`, их можно звать из worker-потоков Wind, вызовы выстроятся в очередь. Геттеры, возвращающие строки, объявлены `main_only`: Wind не разрешает `serialized` для `copy_cstr` результатов.
- Переменная `WIND_TG_API_BASE` заменяет `https://api.telegram.org` на другой адрес, например локальный Bot API сервер.

## Альбомы, редактирование медиа и цитаты

- `wtg_album_clear()`, `wtg_album_add(type, media, caption) -> int`, `wtg_album_add_file(type, path, caption) -> int`, `wtg_album_count() -> int`, `wtg_album_send(chat_id) -> int` - альбом через `sendMediaGroup`, от 2 до 10 элементов. Тип: `photo`, `video`, `document`, `audio` или `animation`. Локальные файлы уходят частями того же multipart-запроса через `attach://`.
- `wtg_edit_media(chat_id, msg_id, type, media, caption) -> int` и `wtg_edit_media_file(chat_id, msg_id, type, path, caption) -> int` - замена медиа в сообщении через `editMessageMedia`.
- `wtg_reply_quote(chat_id, msg_id, text, quote) -> int` - ответ с цитатой части исходного сообщения.
- `wtg_copy_quote(chat_id, from_chat_id, msg_id, quote) -> int` - копия сообщения с цитатой. У `forwardMessage` параметра цитаты в Bot API нет, поэтому тут `copyMessage` с `reply_parameters`.
- `wtg_forward_messages(chat_id, from_chat_id, msg_ids) -> int` - пересылка нескольких сообщений одним запросом, `msg_ids` списком через запятую. Альбом при этом остаётся альбомом.

## Webhook приёмник

- `wtg_set_webhook_secret(url, secret) -> int` - `setWebhook` с секретным токеном.
- `wtg_webhook_set_path(path)` - принимать только этот путь, пустая строка снимает проверку.
- `wtg_webhook_wait(port, secret, timeout_sec) -> int` - ждать одно обновление. `1` значит обновление готово и геттеры заполнены как после `wtg_poll`, `0` значит таймаут, `-1` значит ошибка, текст в `wtg_last_error()`. Запрос с чужим секретом или путём получает `403`, ожидание продолжается.
- `wtg_webhook_close()` - закрыть слушающий сокет.

Слушает только `127.0.0.1`. Telegram ходит по публичному HTTPS, его терминирует обратный прокси и форвардит обычный HTTP на этот порт. Маршруты `http.serve` в Wind тело запроса и заголовки не отдают, поэтому приёмник нативный.

## WebApp initData

- `wtg_webapp_validate(init_data, max_age_sec) -> int` - проверка подписи HMAC-SHA256 по токену бота. При `max_age_sec` больше нуля `auth_date` не должен быть старше этого числа секунд.
- `wtg_webapp_field(init_data, key) -> str` - одно раскодированное поле. Подпись не проверяет, сначала зови `wtg_webapp_validate`.
- `wtg_webapp_user_id(init_data) -> str` - id пользователя из объекта `user`.
