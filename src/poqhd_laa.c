/*
 * 4 GB address space. A 32-bit process gets 2 GB unless its executable has
 * IMAGE_FILE_LARGE_ADDRESS_AWARE set in the file header; Windows reads that
 * when the process starts, so it can not be changed while the game runs.
 *
 * A running executable can not be written, but it can be renamed: a copy of
 * Poq.exe with the flag set takes its place and is used from the next start,
 * the old file is deleted then. Nothing else in the file changes. When Steam
 * restores the original file (verify, update) this simply happens again.
 * memory_4gb=0 turns it off (an executable already changed stays so).
 */
#include <windows.h>
#include <stdio.h>
#include "core.h"
#include "poqhd.h"

static BYTE* laa_read(const char* path, DWORD* size)
{
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);

    if (f == INVALID_HANDLE_VALUE)
        return NULL;

    DWORD read = 0;
    *size = GetFileSize(f, NULL);
    BYTE* data = *size != INVALID_FILE_SIZE && *size > 0x400 ? malloc(*size) : NULL;

    if (data && (!ReadFile(f, data, *size, &read, NULL) || read != *size))
    {
        free(data);
        data = NULL;
    }

    CloseHandle(f);
    return data;
}

static BOOL laa_write(const char* path, const BYTE* data, DWORD size)
{
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    if (f == INVALID_HANDLE_VALUE)
        return FALSE;

    DWORD written = 0;
    BOOL ok = WriteFile(f, data, size, &written, NULL) && written == size && FlushFileBuffers(f);
    CloseHandle(f);

    if (!ok)
        DeleteFileA(path);

    return ok;
}

/* the file header of an image in memory or in a file, NULL if it is not one */
static IMAGE_FILE_HEADER* laa_header(BYTE* image, DWORD size)
{
    if (size < sizeof(IMAGE_DOS_HEADER) || ((IMAGE_DOS_HEADER*)image)->e_magic != IMAGE_DOS_SIGNATURE)
        return NULL;

    DWORD pe = ((IMAGE_DOS_HEADER*)image)->e_lfanew;

    if (pe + sizeof(IMAGE_NT_HEADERS32) > size || ((IMAGE_NT_HEADERS32*)(image + pe))->Signature != IMAGE_NT_SIGNATURE)
        return NULL;

    return &((IMAGE_NT_HEADERS32*)(image + pe))->FileHeader;
}

void poqhd_laa_init()
{
    char exe[MAX_PATH], old[MAX_PATH + 8], next[MAX_PATH + 8];

    if (!GetModuleFileNameA(NULL, exe, MAX_PATH))
        return;

    _snprintf(old, sizeof(old) - 1, "%s.2gb", exe);
    _snprintf(next, sizeof(next) - 1, "%s.4gb", exe);
    old[sizeof(old) - 1] = next[sizeof(next) - 1] = 0;

    /* left from the start that replaced the file; no longer in use */
    DeleteFileA(old);
    DeleteFileA(next);

    IMAGE_FILE_HEADER* running = laa_header((BYTE*)GetModuleHandleA(NULL), 0x1000);

    if (running && (running->Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE))
    {
        poqhd_log("memory: 4 GB address space\n");
        return;
    }

    if (!GetPrivateProfileIntA("PoqHD", "memory_4gb", 1, g_config.ini_path))
    {
        poqhd_log("memory: 2 GB address space (memory_4gb=0)\n");
        return;
    }

    DWORD size = 0;
    BYTE* data = laa_read(exe, &size);
    IMAGE_FILE_HEADER* fh = data ? laa_header(data, size) : NULL;

    if (!fh)
    {
        poqhd_log("memory: 2 GB address space, %s could not be read\n", exe);
        free(data);
        return;
    }

    if (fh->Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE)
    {
        poqhd_log("memory: 2 GB address space now, 4 GB from the next start\n");
        free(data);
        return;
    }

    fh->Characteristics |= IMAGE_FILE_LARGE_ADDRESS_AWARE;

    BOOL ok = laa_write(next, data, size);
    free(data);

    if (ok && MoveFileExA(exe, old, 0))
    {
        if (MoveFileExA(next, exe, 0))
        {
            poqhd_log("memory: 2 GB address space now, %s set to 4 GB from the next start\n", exe);
            return;
        }

        DWORD err = GetLastError();
        MoveFileExA(old, exe, 0);
        SetLastError(err);
    }

    DWORD err = GetLastError();
    DeleteFileA(next);
    poqhd_log("memory: 2 GB address space, %s could not be changed (error %lu)\n", exe, err);
}
