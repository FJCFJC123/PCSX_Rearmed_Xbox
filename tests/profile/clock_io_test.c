/* Win32 integration test. Exercise the production clock, CREATE_NEW, CSV
 * writer and drive fallback. Keep all I/O in the runner's scratch folder. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static const char *missing = "", *denied = "", *full = "", *partial = "", *bad_close = "";
static char current, actual[80];
static unsigned cleanups, chunks;

static BOOL WINAPI test_directory(const char *dir, LPSECURITY_ATTRIBUTES a)
{
    current = dir[0];
    CHECK(strchr("EFG", current) && !strcmp(dir+1, ":\\PS1Prof"));
    if (strchr(missing, current)) { SetLastError(ERROR_PATH_NOT_FOUND); return FALSE; }
    return CreateDirectoryA("prof-scratch", a);
}
static HANDLE WINAPI test_file(const char *name, DWORD access, DWORD share,
    LPSECURITY_ATTRIBUTES a, DWORD mode, DWORD flags, HANDLE template_file)
{
    const char *base = strrchr(name, '\\');
    CHECK(name[0] == current && base && !strncmp(name+1, ":\\PS1Prof\\fixture", 17));
    CHECK(mode == CREATE_NEW);
    if (strchr(denied, current)) { SetLastError(ERROR_ACCESS_DENIED); return INVALID_HANDLE_VALUE; }
    sprintf_s(actual, sizeof(actual), "prof-scratch\\%c-%s", current, base+1);
    chunks = 0;
    return CreateFileA(actual, access, share, a, mode, flags, template_file);
}
static BOOL WINAPI test_write(HANDLE f, LPCVOID data, DWORD len, LPDWORD sent, LPOVERLAPPED ov)
{
    ++chunks;
    if (strchr(full, current)) { SetLastError(ERROR_DISK_FULL); return FALSE; }
    if (strchr(partial, current) && chunks == 2) --len;
    return WriteFile(f, data, len, sent, ov);
}
static BOOL WINAPI test_close(HANDLE f)
{
    BOOL result = CloseHandle(f);
    if (strchr(bad_close, current)) { SetLastError(ERROR_WRITE_FAULT); return FALSE; }
    return result;
}
static BOOL WINAPI test_remove(const char *name)
{
    CHECK(name[0] == current && (strchr(full, current) || strchr(partial, current)));
    CHECK(!strcmp(strrchr(name, '\\')+1, strrchr(actual, '\\')+3));
    ++cleanups;
    CHECK(DeleteFileA(actual));
    return TRUE;
}

#undef CreateDirectory
#define CreateDirectory test_directory
#define CreateFileA test_file
#define WriteFile test_write
#define CloseHandle test_close
#define DeleteFileA test_remove
#define PSX_PROFILE
#define XP_BUILD fixture
#include "../../xbox/xbox_profile.c"

static void capture_rows(unsigned count)
{
    unsigned j;
    xp_button(1); xp_button(0); xp_boundary();
    CHECK(xp_recording && !xp_error && !xp_io_stage && !xp_drive);
    for (j = 0; j < count; ++j) {
        XP_BEGIN(lightrec);
        XP_BEGIN(compile);
        Sleep(j ? 1 : 2);
        xp_compile_done(0x80001234, 256, 0, 0);
        XP_END(lightrec);
        if (j + 1 == count && count < XP_CAPACITY) { xp_button(1); xp_button(0); }
        xp_boundary();
    }
    CHECK(!xp_recording && xp_done == count);
}

int main(void)
{
    xp_init("TESTDISC", 0, 0, 0, 0, 1, 0, 0, 0, 64);
    xp_boundary();
    CHECK(!xp_recording);
    capture_rows(1);
    CHECK(!xp_error && xp_file == 1 && xp_drive == 'E');
    serial = 0;  /* cold start, preserve first file */
    capture_rows(1);
    CHECK(!xp_error && xp_file == 2 && xp_drive == 'E');
    missing = "E";
    capture_rows(1);
    CHECK(!xp_error && xp_drive == 'F' && xp_file == 3 && !xp_io_stage);
    denied = "F";
    capture_rows(1);
    CHECK(!xp_error && xp_drive == 'G' && xp_file == 4);
    missing = "EFG";
    capture_rows(1);
    CHECK(xp_error == 1 && xp_drive == 'E' && !xp_file && !strcmp(xp_io_stage, "DIR"));
    CHECK(xp_io_error == ERROR_PATH_NOT_FOUND);
    missing = "FG"; denied = "E";
    capture_rows(1);
    CHECK(xp_error == 1 && xp_drive == 'E' && !strcmp(xp_io_stage, "OPEN"));
    CHECK(xp_io_error == ERROR_ACCESS_DENIED);
    denied = ""; full = "E";
    capture_rows(1);
    CHECK(xp_error == 2 && !xp_file && !strcmp(xp_io_stage, "WRITE") && xp_io_error == ERROR_DISK_FULL);
    CHECK(cleanups == 1);
    full = ""; missing = ""; partial = "E";
    capture_rows(XP_CAPACITY);
    CHECK(!xp_error && !xp_io_stage && xp_drive == 'F' && xp_file == 5 && chunks > 2);
    CHECK(cleanups == 2 && GetFileAttributesA("prof-scratch\\E-fixture0005.csv") == INVALID_FILE_ATTRIBUTES);
    partial = ""; bad_close = "E"; missing = "FG";
    capture_rows(1);
    CHECK(xp_error == 2 && !xp_file && !strcmp(xp_io_stage, "CLOSE") && xp_io_error == ERROR_WRITE_FAULT);
    bad_close = ""; missing = "";
    capture_rows(1);
    CHECK(!xp_error && xp_drive == 'E' && xp_file == 7 && !xp_io_stage && !xp_io_error);
    CHECK(GetFileAttributesA("prof-scratch\\E-fixture0001.csv") != INVALID_FILE_ATTRIBUTES);
    puts("Real clock, drive fallback, existing file, writes, close, diagnostics and recovery passed");
    return 0;
}
