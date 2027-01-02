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
    wtg_album_clear();
    int a1 = wtg_album_add_file("photo", argv[1], "first");
    int a2 = wtg_album_add("photo", "FILEID2", "second");
    int d = (a1 && a2 && wtg_album_count() == 2) ? wtg_album_send("42") : 0;
    printf("album=%d err=%s\n", d, wtg_last_error());
    int e = wtg_edit_media("42", "7", "video", "VID1", "new cap");
    int f = wtg_reply_quote("42", "7", "answer", "quoted part");
    int g = wtg_forward_messages("42", "-100", "10, 11,12");
    int h = wtg_copy_quote("42", "-100", "10", "quoted part");
    printf("edit=%d quote=%d fwd=%d copyq=%d\n", e, f, g, h);
    int c = wtg_download_file("file';id", argv[2]);
    printf("download=%d err=%s\n", c, wtg_last_error());
    return (a && b && c && d && e && f && g && h) ? 0 : 1;
}
