// The cleaner behind "Logs to share" (log_clean.h). No regular expressions, no allocation per match: a log can have 64 MiB.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "log_clean.h"

static int is_digit(char c) { return c >= '0' && c <= '9'; }
static int is_hex(char c) { return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static int is_word(char c) { return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static int is_sep(char c) { return c == '/' || c == '\\'; }

// p is at a separator: the length of the Users or home directory prefix with any number of either separator, else 0.
static size_t home_folder(const char *p, const char *end) {
    const char *s = p;
    while (s < end && is_sep(*s)) s++;
    static const char *const names[] = {"users", "home"};
    for (int i = 0; i < 2; i++) {
        const size_t k = strlen(names[i]);
        if ((size_t)(end - s) <= k || !is_sep(s[k])) continue;
        size_t j = 0;
        while (j < k && (s[j] | 0x20) == names[i][j]) j++;
        if (j < k) continue;
        s += k;
        while (s < end && is_sep(*s)) s++;
        return (size_t)(s - p);
    }
    return 0;
}

static size_t folder_name(const char *p, const char *end) {
    const char *s = p;
    while (s < end && !is_sep(*s) && (unsigned char)*s >= 32 && !strchr("\"'<>|:*?;,", *s)) s++;
    return (size_t)(s - p);
}

// p starts a word: the length of an IPv4 address, or 0. A version such as 566.36.0.0 is none.
static size_t ipv4(const char *p, const char *end, uint32_t *addr) {
    const char *s = p;
    *addr = 0;
    for (int i = 0; i < 4; i++) {
        unsigned v = 0, k = 0;
        while (s < end && is_digit(*s) && k < 4) v = v * 10 + (unsigned)(*s++ - '0'), k++;
        if (!k || k > 3 || v > 255) return 0;
        *addr = *addr << 8 | v;
        if (i < 3 && (s == end || *s++ != '.')) return 0;
    }
    if (s < end && (is_word(*s) || (*s == '.' && s + 1 < end && is_digit(s[1])))) return 0;
    return (size_t)(s - p);
}

// p starts a word or is a colon: the length of an IPv6 or a hardware address, or 0. A time such as 12:34:56 is none.
static size_t colons(const char *p, const char *end) {
    const char *s = p;
    int groups = 0, two = 1, run = 0, colon = 0, dash = 0, dbl = 0, digit = 0, hexes = 0;
    for (; s < end && s - p < 48; s++) {
        if (is_hex(*s)) {
            if (!run++) groups++;
            digit |= is_digit(*s), hexes++;
            if (run > 4) return 0;
        } else if (*s == ':' || *s == '-') {
            two &= run == 2;
            if (*s == ':') colon++, dbl += s > p && s[-1] == ':';
            else dash++;
            run = 0;
        } else break;
    }
    if (s < end && (is_word(*s) || (*s == '.' && s + 1 < end && is_digit(s[1])))) return 0;   // ::ffff:1.2.3.4: ipv4 takes it
    while (s > p + 1 && (s[-1] == ':' || s[-1] == '-') && s[-2] != ':') colon -= s[-1] == ':', dash -= s[-1] == '-', s--, run = 2;
    if (groups == 6 && two && run == 2 && ((colon == 5 && !dash) || (dash == 5 && !colon))) return (size_t)(s - p);
    if (dash || dbl > 1 || !digit) return 0;
    if (dbl ? groups >= 2 && groups < 8 && hexes >= 4 : colon == 7 && groups == 8) return (size_t)(s - p);
    return 0;
}

char *log_clean(LogClean *c, const char *in, size_t n, size_t *out_n) {
    char *out = n < SIZE_MAX / 4 ? malloc(3 * n + 64) : NULL;   // no replacement is three times as long as what it replaces
    if (!out) return NULL;
    const char *end = in + n;
    size_t o = 0;
    for (const char *p = in; p < end;) {
        const int start = p == in || !is_word(p[-1]);
        size_t k = 0;
        char say[40] = "";
        uint32_t a;
        if (is_sep(*p) && (k = home_folder(p, end))) {
            const size_t name = folder_name(p + k, end);
            memcpy(out + o, p, k);
            o += k, p += k;
            if (!name) continue;
            memcpy(out + o, "player", 6);
            o += 6, p += name, c->removed++;
            continue;
        }
        if (start && is_digit(*p) && (p == in || p[-1] != '.') && (k = ipv4(p, end, &a))) {
            if (a >> 24 == 127 || !a || a == UINT32_MAX || a >> 16 == (10u << 8 | 240)) {
                memcpy(out + o, p, k);
                o += k, p += k;
                continue;
            }
            const int home = a >> 24 == 10 || a >> 20 == (172u << 4 | 1) || a >> 16 == (192u << 8 | 168);
            unsigned i = 0;
            while (i < c->addrs && c->addr[i] != a) i++;
            if (i == c->addrs && i < LOG_CLEAN_KEEP) c->addr[c->addrs++] = a;
            if (i < LOG_CLEAN_KEEP) snprintf(say, sizeof say, home ? "[home IP %u]" : "[IP %u]", i + 1);
            else strcpy(say, home ? "[home IP]" : "[IP]");
        } else if (start && is_digit(*p) && end - p >= 17 && !memcmp(p, "7656119", 7)) {
            while (k < 18 && p + k < end && is_digit(p[k])) k++;
            if (k == 17 && (p + k == end || !is_word(p[k]))) strcpy(say, "[Steam ID]");
        } else if (start && end - p > 6 && !memcmp(p, "SPRD1-", 6)) {
            for (k = 6; p + k < end && (is_word(p[k]) || p[k] == '-'); k++) {}
            strcpy(say, "[invitation]");
        }
        if (!say[0] && start && (is_hex(*p) || (*p == ':' && p + 1 < end && p[1] == ':')) && (p == in || (p[-1] != ':' && p[-1] != '-')) &&
            (k = colons(p, end)))
            strcpy(say, "[address]");
        if (say[0]) {
            const size_t w = strlen(say);
            memcpy(out + o, say, w);
            o += w, p += k, c->removed++;
        } else out[o++] = *p++;
    }
    out[o] = 0;
    *out_n = o;
    return out;
}
