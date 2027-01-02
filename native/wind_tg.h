#ifndef WIND_TG_H
#define WIND_TG_H

void        wtg_init(const char *token);
void        wtg_set_parse_mode(const char *mode);
int         wtg_poll(int timeout_sec);
void        wtg_ack(void);
void        wtg_set_auto_ack(int on);
void        wtg_set_poll_limit(int n);
int         wtg_set_allowed_updates(const char *csv);
int         wtg_pending(void);
void        wtg_set_retries(int n);
int         wtg_get_retries(void);
void        wtg_state_file(const char *path);
void        wtg_save_offset(void);
long long   wtg_offset(void);
const char *wtg_offset_str(void);
void        wtg_set_offset(long long offset);
int         wtg_offset_int(void);
void        wtg_set_offset_int(int offset);

const char *wtg_update_type(void);
const char *wtg_update_raw(void);
long long   wtg_update_id(void);
int         wtg_update_id_int(void);
const char *wtg_chat_id(void);
const char *wtg_user_id(void);
const char *wtg_text(void);
const char *wtg_username(void);
const char *wtg_first_name(void);
const char *wtg_chat_type(void);
const char *wtg_msg_id(void);
const char *wtg_file_id(void);
const char *wtg_last_error(void);
int         wtg_is_callback(void);
const char *wtg_callback_data(void);
const char *wtg_cb_action(void);
const char *wtg_cb_payload(void);
const char *wtg_cb_make(const char *action, const char *payload);
int         wtg_is_inline(void);
const char *wtg_inline_query(void);
int         wtg_is_pre_checkout(void);

int         wtg_send(const char *chat_id, const char *text);
int         wtg_reply(const char *text);
int         wtg_reply_to(const char *chat_id, const char *msg_id, const char *text);
int         wtg_edit(const char *chat_id, const char *msg_id, const char *text);
int         wtg_edit_caption(const char *chat_id, const char *msg_id, const char *caption);
int         wtg_edit_kb(const char *chat_id, const char *msg_id);
int         wtg_delete(const char *chat_id, const char *msg_id);
int         wtg_forward(const char *chat_id, const char *from_chat_id, const char *msg_id);
int         wtg_copy_message(const char *chat_id, const char *from_chat_id, const char *msg_id);
int         wtg_pin(const char *chat_id, const char *msg_id);
int         wtg_unpin(const char *chat_id, const char *msg_id);
int         wtg_action(const char *chat_id, const char *action);
int         wtg_send_photo(const char *chat_id, const char *photo, const char *caption);
int         wtg_send_photo_file(const char *chat_id, const char *path, const char *caption);
int         wtg_send_document(const char *chat_id, const char *doc, const char *caption);
int         wtg_send_document_file(const char *chat_id, const char *path, const char *caption);
int         wtg_send_audio(const char *chat_id, const char *audio, const char *caption);
int         wtg_send_audio_file(const char *chat_id, const char *path, const char *caption);
int         wtg_send_video(const char *chat_id, const char *video, const char *caption);
int         wtg_send_video_file(const char *chat_id, const char *path, const char *caption);
int         wtg_send_voice(const char *chat_id, const char *voice, const char *caption);
int         wtg_send_voice_file(const char *chat_id, const char *path, const char *caption);
int         wtg_send_sticker(const char *chat_id, const char *sticker);
int         wtg_send_location(const char *chat_id, double lat, double lon);
int         wtg_send_poll(const char *chat_id, const char *question, const char *opt1, const char *opt2);
int         wtg_ban(const char *chat_id, const char *user_id);
int         wtg_unban(const char *chat_id, const char *user_id);
int         wtg_set_command(const char *cmd, const char *desc);
int         wtg_clear_commands(void);
const char *wtg_get_me(void);
int         wtg_send_dice(const char *chat_id, const char *emoji);
int         wtg_send_contact(const char *chat_id, const char *phone, const char *first_name);
int         wtg_send_venue(const char *chat_id, double lat, double lon, const char *title, const char *address);
int         wtg_leave_chat(const char *chat_id);
int         wtg_set_chat_title(const char *chat_id, const char *title);
int         wtg_set_chat_description(const char *chat_id, const char *desc);
int         wtg_get_chat_member_count(const char *chat_id);
int         wtg_restrict_user(const char *chat_id, const char *user_id, int can_send);
int         wtg_reply_kb_remove(const char *chat_id, const char *text);
int         wtg_download_file(const char *file_id, const char *save_path);
int         wtg_react(const char *chat_id, const char *msg_id, const char *emoji);
int         wtg_create_topic(const char *chat_id, const char *name);
int         wtg_send_topic(const char *chat_id, const char *thread_id, const char *text);
int         wtg_answer_inline(const char *title, const char *text);
int         wtg_send_invoice(const char *chat_id, const char *title, const char *desc,
                             const char *payload, const char *provider_token,
                             const char *currency, int amount_cents);
int         wtg_answer_pre_checkout(int ok);
int         wtg_set_webhook(const char *url);
int         wtg_delete_webhook(void);
int         wtg_delete_webhook_pending(int drop_pending);
const char *wtg_get_webhook_info(void);
const char *wtg_get_chat(const char *chat_id);
const char *wtg_get_chat_admins(const char *chat_id);
const char *wtg_get_chat_member(const char *chat_id, const char *user_id);
const char *wtg_get_user_photos(const char *user_id);
int         wtg_send_animation(const char *chat_id, const char *anim, const char *caption);
int         wtg_send_video_note(const char *chat_id, const char *video_note);
int         wtg_stop_poll(const char *chat_id, const char *msg_id);
int         wtg_delete_reactions(const char *chat_id, const char *msg_id);

/* Inline keyboard builder */
void        wtg_kb_clear(void);
int         wtg_kb_overflow(void);
void        wtg_kb_add(const char *text, const char *cb_data);
void        wtg_kb_add_url(const char *text, const char *url);
void        wtg_kb_row(void);
int         wtg_send_kb(const char *chat_id, const char *text);
int         wtg_reply_kb(const char *text);
int         wtg_answer_callback(const char *text);

/* Reply keyboard builder */
void        wtg_rkb_clear(void);
void        wtg_rkb_add(const char *text);
void        wtg_rkb_row(void);
int         wtg_send_rkb(const char *chat_id, const char *text);

const char *wtg_export_invite_link(const char *chat_id);
int         wtg_promote_user(const char *chat_id, const char *user_id, int can_manage);
int         wtg_get_updates_count(void);


/* Media groups (albums), media editing, quotes */
void        wtg_album_clear(void);
int         wtg_album_count(void);
int         wtg_album_add(const char *type, const char *media, const char *caption);
int         wtg_album_add_file(const char *type, const char *path, const char *caption);
int         wtg_album_send(const char *chat_id);
int         wtg_edit_media(const char *chat_id, const char *msg_id,
                           const char *type, const char *media, const char *caption);
int         wtg_edit_media_file(const char *chat_id, const char *msg_id,
                                const char *type, const char *path, const char *caption);
int         wtg_reply_quote(const char *chat_id, const char *msg_id,
                            const char *text, const char *quote);
int         wtg_copy_quote(const char *chat_id, const char *from_chat_id,
                           const char *msg_id, const char *quote);
int         wtg_forward_messages(const char *chat_id, const char *from_chat_id,
                                 const char *msg_ids);

int         wtg_webapp_validate(const char *init_data, int max_age_sec);
const char *wtg_webapp_field(const char *init_data, const char *key);
const char *wtg_webapp_user_id(const char *init_data);

void        wtg_webhook_set_path(const char *path);
int         wtg_webhook_wait(int port, const char *secret, int timeout_sec);
void        wtg_webhook_close(void);
int         wtg_set_webhook_secret(const char *url, const char *secret);

#endif
