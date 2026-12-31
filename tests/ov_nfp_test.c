// The amiibo reader of runtime/ov_nfp.c, driven the way Splatoon Raiders drives it, on a made-up tag.
#include "../runtime/ov_nfp.c"
#include <assert.h>
#include <stdarg.h>
#include <stdlib.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

static uint64_t t = 1000000000ull;
static const char *setting;
static int handheld, logs;
uint64_t kern_now_ns(void) { return t; }
const char *cfg_get(const char *name) { assert(!strcmp(name, "TOTK_AMIIBO")); return setting; }
int ov_handheld(void) { return handheld; }
void kern_bind_system_event(Cpu *c, uint64_t ev, int autoclear) { (void)c; (void)ev; assert(!autoclear); }
void plat_mutex_lock(PlatMutex *m) { assert(!m->p); m->p = m; }
void plat_mutex_unlock(PlatMutex *m) { assert(m->p); m->p = NULL; }
static char exe[PLAT_PATH_MAX];
int plat_exe_path(char *out, size_t cap) { snprintf(out, cap, "%s/game.exe", exe); return (int)strlen(out); }
void rt_log(const char *fmt, ...) { (void)fmt; logs++; }
_Noreturn void rt_fatal(const char *fmt, ...) { (void)fmt; abort(); }

static uint32_t call(void (*fn)(Cpu *), const void *a, const void *b, uint64_t d) {
    static Cpu c;
    c.x[0] = (uint64_t)(uintptr_t)a, c.x[1] = (uint64_t)(uintptr_t)b, c.x[2] = d;
    fn(&c);
    assert(!lock.p);
    return (uint32_t)c.x[0];
}
static const uint64_t dev = 1;
#define STATE() call(ov_device_state, &dev, 0, 0)
#define MS(n) (t += (n) * 1000000ull)

static void dump(const char *name, uint8_t id, size_t size, int bad) {
    uint8_t d[DUMP_MAX] = {4, 1, id, 0, 5, 6, 7, 0x80};
    d[3] = 0x88 ^ d[0] ^ d[1] ^ d[2], d[8] = (d[4] ^ d[5] ^ d[6] ^ d[7]) + bad;
    memcpy(d + 12, "\xF1\x10\xFF\xEE", 4);
    memcpy(d + MODEL_OFFSET, "\x12\x34\x56\x01\x78\x9A\x04\x02", 8);
    char path[PLAT_PATH_MAX * 2];
    snprintf(path, sizeof path, "%s/amiibo/%s", exe, name);
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(d, 1, size, f) == size);
    fclose(f);
}

int main(int argc, char **argv) {
    assert(argc == 3);
    snprintf(exe, sizeof exe, "%s", argv[1]);
    dump("a.bin", 1, 540, 0), dump("b.bin", 2, 532, 0), dump("bad.bin", 3, 540, 1), dump("short.bin", 4, 100, 0);
    uint64_t h[4] = {0};
    int32_t n = 7;
    uint32_t id = 9;
    TagInfo ti = {0};
    ModelInfo mi = {0};
    CommonInfo ci = {0};

    // nothing chosen: no reader, for every call
    assert(call(ov_list, h, &n, 4) == 0x8073 && n == 0);
    assert(call(ov_npad_id, &id, &dev, 0) == 0x8073 && call(ov_start, &dev, 0, 0) == 0x8073);
    assert(call(ov_stop, &dev, 0, 0) == 0x8073 && call(ov_mount, &dev, 0, 1) == 0x8073);
    assert(call(ov_tag_info, &ti, &dev, 0) == 0x8073 && call(ov_model_info, &mi, &dev, 0) == 0x8073 && STATE() == 0);

    // one tap: found, read, mounted, gone; the same figure does not come back until the game asks again
    setting = "a.bin";
    assert(call(ov_list, h, &n, 9) == 0 && n == 1 && h[0]);
    assert(call(ov_npad_id, &id, &dev, 0) == 0 && id == 0);
    handheld = 1;
    assert(call(ov_npad_id, &id, &dev, 0) == 0 && id == 0x20);
    assert(call(ov_start, &dev, 0, 0) == 0 && STATE() == ST_SEARCHING && call(ov_start, &dev, 0, 0) == R_WRONG_STATE);
    assert(call(ov_mount, &dev, 0, 1) == R_WRONG_STATE);
    MS(400);
    assert(STATE() == ST_FOUND && call(ov_model_info, &mi, &dev, 0) == R_WRONG_STATE);
    assert(call(ov_tag_info, &ti, &dev, 0) == 0 && ti.uid_length == 7 && !memcmp(ti.uid, "\4\1\1\5\6\7\x80\0\0\0", 10));
    assert(ti.protocol == 1 && ti.tag_type == 2);
    assert(call(ov_mount, &dev, 0, 1) == 0 && STATE() == ST_MOUNTED && call(ov_tag_info, &ti, &dev, 0) == 0);
    assert(call(ov_model_info, &mi, &dev, 0) == 0 && mi.character[0] == 0x12 && mi.character[1] == 0x34);
    assert(mi.variant == 0x56 && mi.type == 1 && mi.model == 0x789A && mi.series == 4);
    assert(call(ov_register_info, &mi, &dev, 0) == 0xF073);   // the code Raiders takes for "not registered"
    assert(call(ov_common_info, &ci, &dev, 0) == 0 && ci.year == 2000 && ci.application_area_size == 0xD8);
    MS(1600);
    assert(STATE() == ST_REMOVED && call(ov_model_info, &mi, &dev, 0) == R_TAG_REMOVED);
    MS(60000);
    assert(STATE() == ST_REMOVED);

    // another figure chosen on the open reader; one that is no dump is refused and logged once
    setting = "bad.bin", logs = 0;
    assert(STATE() == ST_REMOVED && STATE() == ST_REMOVED && logs == 1);
    setting = "b.bin";
    assert(STATE() == ST_FOUND && call(ov_tag_info, &ti, &dev, 0) == 0 && ti.uid[2] == 2);
    assert(call(ov_stop, &dev, 0, 0) == 0 && STATE() == ST_INITIALIZED);
    static const char *const refused[] = {"short.bin", "missing.bin", "../amiibo/a.bin", "C:a.bin"};
    for (int i = 0; i < 4; i++) {
        setting = refused[i];
        assert(call(ov_start, &dev, 0, 0) == 0);
        MS(400);
        assert(STATE() == ST_SEARCHING && call(ov_stop, &dev, 0, 0) == 0);
    }

    // a second detection reads the same figure again
    setting = "b.bin";
    assert(call(ov_start, &dev, 0, 0) == 0 && MS(400) && STATE() == ST_FOUND);
    call(ov_finalize, 0, 0, 0);
    assert(state == ST_INITIALIZED);
    assert(!load("."));
#ifndef _WIN32
    char fifo[PLAT_PATH_MAX * 2], link[PLAT_PATH_MAX * 2];
    snprintf(fifo, sizeof fifo, "%s/amiibo/pipe.bin", exe);
    snprintf(link, sizeof link, "%s/amiibo/link.bin", exe);
    assert(!mkfifo(fifo, 0600) && !symlink("pipe.bin", link));
    assert(!load("pipe.bin") && !load("link.bin"));
    assert(!unlink(link) && !unlink(fifo));
    assert(!symlink("a.bin", link) && !load("link.bin") && !unlink(link));
#else
    assert(!load("NUL.bin"));
#endif
    snprintf(exe, sizeof exe, "%s", argv[2]);
    if (load("a.bin")) {
        fprintf(stderr, "a linked amiibo folder was followed\n");
        return 1;
    }
    puts("ov_nfp: ok");
    return 0;
}
