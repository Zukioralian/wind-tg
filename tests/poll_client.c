#include "wind_tg.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Driven by tests/test_poll.py.
   argv: state_path ack(0/1) max_polls
   Prints one line per update, fields separated by '|'. */
int main(int argc, char **argv) {
    if (argc != 4) return 2;
    wtg_init("123456:TESTTOKEN");
    wtg_set_retries(0);
    wtg_state_file(argv[1]);
    if (!wtg_set_allowed_updates("message, callback_query, poll_answer, edited_message"))
        return 3;
    wtg_set_poll_limit(100);
    int ack = atoi(argv[2]);
    int max_polls = atoi(argv[3]);
    for (int i = 0; i < max_polls; i++) {
        if (!wtg_poll(1)) {
            printf("empty err=%s\n", wtg_last_error());
            return 0;
        }
        printf("%s|%lld|%s|%s|%s|%s|%s|%s|%s\n",
               wtg_update_type(), wtg_update_id(), wtg_chat_id(),
               wtg_user_id(), wtg_username(), wtg_text(),
               wtg_callback_data(), wtg_file_id(), wtg_update_raw());
        fflush(stdout);
        if (ack) wtg_ack();
    }
    return 0;
}
