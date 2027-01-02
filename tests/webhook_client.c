#include "wind_tg.h"
#include <stdio.h>
#include <stdlib.h>

/* Driven by tests/test_webhook.py: wait for one update on argv[1]. */
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    wtg_init("123456:TESTTOKEN");
    wtg_webhook_set_path("/hook");
    int r = wtg_webhook_wait(atoi(argv[1]), "s3cret", 10);
    printf("r=%d type=%s text=%s chat=%s\n", r, wtg_update_type(),
           wtg_text(), wtg_chat_id());
    int t = wtg_webhook_wait(atoi(argv[1]), "s3cret", 1);
    printf("timeout=%d\n", t);
    wtg_webhook_close();
    return r == 1 && t == 0 ? 0 : 1;
}
