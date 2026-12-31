// A file supplied by the player must not tie up a game thread waiting for a pipe or a device.
#include "platform.h"
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

int64_t plat_read_plain(const char *dir, const char *name, void *buf, uint32_t cap) {
    enum { CAP = PLAT_PATH_MAX * 3 };
    wchar_t path[CAP];
    if (strpbrk(name, "/\\:") || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir, -1, path, CAP)) return -1;
    // Keep the directory open without delete sharing so it cannot be replaced by a junction before the file opens.
    HANDLE folder = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (folder == INVALID_HANDLE_VALUE) return -1;
    BY_HANDLE_FILE_INFORMATION info;
    HANDLE file = INVALID_HANDLE_VALUE;
    // The extended path keeps a name such as COM1.bin from opening a serial port.
    DWORD n = GetFinalPathNameByHandleW(folder, path, CAP, FILE_NAME_OPENED);
    if (n && n < CAP - 1 && GetFileInformationByHandle(folder, &info) &&
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == FILE_ATTRIBUTE_DIRECTORY &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, path + n + 1, CAP - n - 1)) {
        path[n] = L'\\';
        file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    }
    CloseHandle(folder);
    if (file == INVALID_HANDLE_VALUE) return -1;
    int64_t result = -1;
    DWORD got;
    if (GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &info) &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) &&
        ReadFile(file, buf, cap, &got, NULL)) result = got;
    CloseHandle(file);
    return result;
}
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

int64_t plat_read_plain(const char *dir, const char *name, void *buf, uint32_t cap) {
    if (strchr(name, '/')) return -1;
    int folder = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (folder < 0) return -1;
    // Avoid opening devices. If the file changes between the checks, even a FIFO opens without waiting for a writer.
    struct stat st;
    int fd = -1;
    if (!fstatat(folder, name, &st, AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode))
        fd = openat(folder, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    close(folder);
    if (fd < 0) return -1;
    ssize_t got = -1;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode)) {
        do got = read(fd, buf, cap);
        while (got < 0 && errno == EINTR);
    }
    close(fd);
    return got;
}
#endif
