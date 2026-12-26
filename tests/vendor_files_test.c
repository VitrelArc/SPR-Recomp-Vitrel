// Test of runtime/vendor_files.c outside the game (tests/vendor_files_test.py builds it into an empty folder and runs it).
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

#include "platform/platform.h"
#include "vendor_files.h"

void rt_log(const char *f, ...) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); putchar('\n'); fflush(stdout); }
uint64_t plat_now_ns(void) { return GetTickCount64() * 1000000ull + 1; }
static PlatThreadFn fn;
static void *fn_arg;
static DWORD WINAPI run(void *x) { (void)x; fn(fn_arg); return 0; }
int plat_thread_spawn(PlatThreadFn f, void *arg, const char *name, size_t stack) {
    (void)name, (void)stack;
    fn = f, fn_arg = arg;
    HANDLE h = CreateThread(NULL, 0, run, NULL, 0, NULL);
    return h ? CloseHandle(h), 1 : 0;
}

// <vendor: 0 AMD, 1 NVIDIA> [cancel]: prints the state at the end
int main(int argc, char **argv) {
    int v = argc > 1 && argv[1][0] == '1', cancel = argc > 2 && !strcmp(argv[2], "cancel"), pc = 0, last = 0, s;
    printf("before %d\n", vendor_files_state(v, NULL));
    if (!vendor_files_start(v)) return 2;
    if (vendor_files_start(!v)) return 3;   // one at a time
    while ((s = vendor_files_state(v, &pc)) == VENDOR_LOADING) {
        if (pc < last || pc > 100) return 4;
        last = pc;
        if (cancel && pc >= 5) vendor_files_cancel();
        Sleep(5);
    }
    printf("after %d generation %u error \"%s\"\n", s, vendor_files_generation(), vendor_files_error());
    return 0;
}
