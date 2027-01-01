#include "wind_tg.h"
#include <stdio.h>

/* Driven by tests/test_poll.py. Prints one line per update, fields
   separated by '|' so the script can assert exact values. */
int main(void) {
    wtg_init("123456:TESTTOKEN");
    wtg_set_retries(0);
    for (int i = 0; i < 8; i++) {
        if (!wtg_poll(1)) {
            printf("empty err=%s\n", wtg_last_error());
            return 0;
        }
        printf("%s|%lld|%s|%s|%s|%s|%s|%s|%s\n",
               wtg_update_type(), wtg_update_id(), wtg_chat_id(),
               wtg_user_id(), wtg_username(), wtg_text(),
               wtg_callback_data(), wtg_file_id(), wtg_update_raw());
        fflush(stdout);
    }
    return 0;
}
