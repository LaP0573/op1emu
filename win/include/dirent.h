/* Stand-in for <dirent.h> on Windows, over FindFirstFileA (win/win_compat.c). Only d_name is filled in. */
#ifndef WIN_DIRENT_H
#define WIN_DIRENT_H
struct dirent { char d_name[260]; };
typedef struct op1_dir DIR;
DIR *opendir (const char *path);
struct dirent *readdir (DIR *d);
int closedir (DIR *d);
#endif
