// log_clean.c: what must go and what must stay. With a file as argument it writes the cleaned text to stdout.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log_clean.h"

static int bad;
static void is(LogClean *c, const char *in, const char *want) {
    size_t n;
    char *got = log_clean(c, in, strlen(in), &n);
    if (!got || strcmp(got, want) || n != strlen(want)) printf("in:   %s\ngot:  %s\nwant: %s\n", in, got ? got : "-", want), bad++;
    free(got);
}
static void stays(const char *in) { LogClean c = {0}; is(&c, in, in); if (c.removed) bad++; }

int main(int argc, char **argv) {
    LogClean c = {0};
    if (argc == 2) {
        FILE *f = fopen(argv[1], "rb");
        if (!f) return 2;
        static char buf[64 << 20];
        size_t n = fread(buf, 1, sizeof buf, f), m;
        char *out = log_clean(&c, buf, n, &m);
        fclose(f);
        if (!out) return 2;
        fwrite(out, 1, m, stdout);
        free(out);
        fprintf(stderr, "%u removed\n", c.removed);
        return 0;
    }
    is(&c, "uses Ethernet, address 192.168.1.20", "uses Ethernet, address [home IP 1]");
    is(&c, "8.8.8.8:28472 and 192.168.1.20, then 8.8.8.8.", "[IP 2]:28472 and [home IP 1], then [IP 2].");
    is(&c, "1.2.3.4 1.2.3.4", "[IP 3] [IP 3]");
    is(&c, "172.16.0.1 172.32.0.1 100.64.0.1 (10.0.0.1)", "[home IP 4] [IP 5] [IP 6] ([home IP 7])");
    is(&c, "at C:\\U" "sers\\Jane Doe\\Games\\spr.ini", "at C:\\U" "sers\\player\\Games\\spr.ini");
    is(&c, "{\"dir\": \"C:\\\\U" "sers\\\\jane\\\\Games\"} c:/u" "sers/jane", "{\"dir\": \"C:\\\\U" "sers\\\\player\\\\Games\"} c:/u" "sers/player");
    is(&c, "/home/deck/Games and '/U" "sers/jane'", "/home/player/Games and '/U" "sers/player'");
    is(&c, "fe80::1c2b:3d4e:5f60:7a8b%5 2001:db8:85a3:0:0:8a2e:370:7334", "[address]%5 [address]");
    is(&c, "[2001:db8::1]:443 ::ffff:8.8.8.8", "[[address]]:443 ::ffff:[IP 2]");
    is(&c, "pad a4:c1:38:0F:12:9b, A4-C1-38-0F-12-9B: lost", "pad [address], [address]: lost");
    is(&c, "peer 76561198000000001 x", "peer [Steam ID] x");
    is(&c, "got SPRD1-AbC_d-9 now", "got [invitation] now");
    stays("LAN Play uses Steam, address 10.240.0.2, in a room opened here; 127.0.0.1 0.0.0.0 255.255.255.255");
    stays("driver version 566.36.0.0, 32.0.15.8088, api 1.4.303, v2.1.0.0x and 1.2.3 1.2.3.4.5");
    stays("12:34:56 2026-12-29T17:30:12 17:30:12.123 0:12:34:56 std::string ImGui::Begin a::b ::1");
    stays("ab-cd-ef 12-34-56-78 deadbeef:1 0x7656119800000000 76561198000000001234 main+0x4e030c8");
    stays("home/x my home / Users: 4 \\U" "sers\\");
    if (!bad) puts("log_clean passed");
    return bad != 0;
}
