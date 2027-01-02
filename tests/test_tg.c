#include "wind_tg.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static int fails = 0;

#define CHECK(cond) do { \
    if (!(cond)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

int main(void) {
    /* Callback data helpers. */
    CHECK(strcmp(wtg_cb_make("buy", "42"), "buy:42") == 0);
    CHECK(strcmp(wtg_cb_make("a:b", "x"), "") == 0);
    CHECK(strcmp(wtg_cb_make("menu", ""), "menu:") == 0);

    /* Offset persistence: save, reset, load back. */
    if (system("rm -rf /tmp/wtg_test") != 0) return 1;
    wtg_state_file("/tmp/wtg_test/state/offset");
    CHECK(wtg_offset() == 0);
    wtg_set_offset(987654321LL);
    wtg_save_offset();
    wtg_set_offset(0);
    CHECK(wtg_offset() == 0);
    wtg_state_file("/tmp/wtg_test/state/offset");
    CHECK(wtg_offset() == 987654321LL);
    CHECK(strcmp(wtg_offset_str(), "987654321") == 0);
    CHECK(wtg_offset_int() == 987654321);
    wtg_set_offset(4294967296LL);
    CHECK(wtg_offset_int() == -1);
    CHECK(strcmp(wtg_offset_str(), "4294967296") == 0);
    wtg_set_offset_int(42);
    CHECK(wtg_offset() == 42);
    wtg_set_offset(-5);
    CHECK(wtg_offset() == 0);

    /* Retry setting is clamped. */
    wtg_set_retries(-1);
    CHECK(wtg_get_retries() == 0);
    wtg_set_retries(5);
    CHECK(wtg_get_retries() == 5);

    /* Keyboard builders stop at their bound instead of overflowing. */
    wtg_kb_clear();
    wtg_rkb_clear();
    CHECK(wtg_kb_overflow() == 0);
    char long_text[300];
    memset(long_text, 'x', sizeof long_text - 1);
    long_text[sizeof long_text - 1] = '\0';
    for (int i = 0; i < 200; i++) {
        wtg_kb_add(long_text, "cb");
        wtg_kb_add_url("site", "https://example.com/");
        wtg_kb_row();
        wtg_rkb_add(long_text);
        wtg_rkb_row();
    }
    CHECK(wtg_kb_overflow() == 1);
    wtg_kb_clear();
    wtg_rkb_clear();
    CHECK(wtg_kb_overflow() == 0);
    wtg_kb_add("ok", "cb:1");
    CHECK(wtg_kb_overflow() == 0);

    /* Ids are JSON numbers in request bodies; reject anything else
       before a request is made. */
    wtg_init("123456:TESTTOKEN");
    CHECK(wtg_send("42,\"text\":\"injected", "hi") == 0);
    CHECK(strstr(wtg_last_error(), "not a number") != NULL);
    CHECK(wtg_send("@channel", "hi") == 0);
    CHECK(wtg_delete("42", "1} , {\"x\":1") == 0);
    CHECK(strcmp(wtg_get_chat("42;id"), "") == 0);
    CHECK(wtg_send_location("42", 1.0 / 0.0, 0.0) == 0);

    /* WebApp initData: signature made with the token above. */
    const char *init_data =
        "auth_date=1798891038&query_id=AAE1"
        "&user=%7B%22id%22%3A424242%2C%22first_name%22%3A%22A+B%22%7D"
        "&hash=41c2825be9df8af43fdf07a38fd5fac5e1e70f7b366a64ed763482af8afbdad7";
    CHECK(wtg_webapp_validate(init_data, 0) == 1);
    CHECK(strcmp(wtg_webapp_user_id(init_data), "424242") == 0);
    CHECK(strcmp(wtg_webapp_field(init_data, "query_id"), "AAE1") == 0);
    CHECK(wtg_webapp_validate("auth_date=1798891038&hash=0000000000000000000000000000000000000000000000000000000000000000", 0) == 0);
    const char *old_data =
        "auth_date=1000000000&query_id=AAE1"
        "&user=%7B%22id%22%3A424242%2C%22first_name%22%3A%22A+B%22%7D"
        "&hash=bacfcebde1f201078a687e6c8e8d9ff867666511bce51a83270d4fc84079aa3b";
    CHECK(wtg_webapp_validate(old_data, 3600) == 0);

    if (fails) {
        fprintf(stderr, "%d checks failed\n", fails);
        return 1;
    }
    printf("all telegram helper checks passed\n");
    return 0;
}
