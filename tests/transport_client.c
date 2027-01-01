#include "wind_tg.h"
#include <stdio.h>
#include <string.h>

/* Driven by tests/test_transport.py against a local HTTP server.
   argv: photo_path save_path */
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    wtg_init("SECRETTOKEN123:abc_DEF");
    wtg_set_retries(0);
    int a = wtg_send("42", "x'; touch /tmp/wtg_pwned; echo ' \" $(id) `id`\nsecond");
    printf("send=%d err=%s\n", a, wtg_last_error());
    int b = wtg_send_photo_file("42", argv[1], "cap'; touch /tmp/wtg_pwned2 \" \n;type=text/html");
    printf("photo=%d err=%s\n", b, wtg_last_error());
    int c = wtg_download_file("file';id", argv[2]);
    printf("download=%d err=%s\n", c, wtg_last_error());
    return (a && b && c) ? 0 : 1;
}
