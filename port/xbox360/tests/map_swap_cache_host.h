/*
MAP_SWAP_CACHE_HOST.H

The few console calls src/x360_map_swap_cache.c makes, over POSIX, for its
host test (map_swap_cache_test.c): the cache's folder is the test's, and
the drive's free space is what the test says.
*/

#ifndef __MAP_SWAP_CACHE_HOST_H
#define __MAP_SWAP_CACHE_HOST_H

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef int BOOL;
typedef unsigned int DWORD;
typedef void *HANDLE;
typedef union
{
	unsigned long long QuadPart;
} ULARGE_INTEGER;
typedef struct
{
	DWORD dwFileAttributes;
	char cFileName[260];
} WIN32_FIND_DATAA;

#define INVALID_HANDLE_VALUE ((HANDLE)0)
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define MOVEFILE_REPLACE_EXISTING 1
#define _snprintf snprintf

/* the free bytes the drive reports (the test sets it) */

extern unsigned long long host_free_bytes;
#define DRIVE_ROOT "."
#define CACHE_ROOT "test-cache"
#define SEPARATOR "/"

DWORD GetTickCount(void);
BOOL CreateDirectoryA(const char *path, void *attributes);
BOOL DeleteFileA(const char *path);
BOOL MoveFileExA(const char *from, const char *to, DWORD flags);
BOOL GetDiskFreeSpaceExA(const char *path, ULARGE_INTEGER *available, ULARGE_INTEGER *total, ULARGE_INTEGER *free);
HANDLE FindFirstFileA(const char *search, WIN32_FIND_DATAA *data);
BOOL FindNextFileA(HANDLE find, WIN32_FIND_DATAA *data);
BOOL FindClose(HANDLE find);
void x360_log(const char *format, ...);

#endif
