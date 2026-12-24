// Files on the card. Deleting or replacing a file that is in use would damage a
// FAT card, so every open file is known here and such changes wait or fail.
#pragma once
#include "util.h"

typedef struct File File;
typedef struct { bool dir, regular; int64_t size; time_t mtime; } FsInfo;
typedef struct { char *name; FsInfo info; } FsEntry;
enum { FS_READ, FS_WRITE, FS_APPEND, FS_UPDATE }; // FS_UPDATE writes into an existing file

bool fs_stat(const char *path, FsInfo *out);
File *fs_open(const char *path, int how); // errno says why not; EBUSY if in use
int fs_read(File *f, void *p, int n);     // -1 on errors
bool fs_write(File *f, const void *p, size_t n);
bool fs_seek(File *f, int64_t at);
bool fs_close(File *f);                   // false if the end could not be written
bool fs_remove(const char *path);         // a file or an empty folder
bool fs_remove_all(const char *path, int depth);
bool fs_rename(const char *from, const char *to);  // fails if to exists
bool fs_replace(const char *from, const char *to); // replaces a file
bool fs_mkdir(const char *path);
bool fs_mkdirs(Pool *p, const char *path);
int fs_list(Pool *p, const char *path, FsEntry **out); // -1 on errors; at most FS_LIST entries
// fs_lists says whether a folder has an entry of this name, in any case unless exact.
bool fs_lists(const char *dir, const char *name, bool exact);
// fs_private says whether a path is, or is inside of, the folder of the settings.
bool fs_private(const char *path);
// fs_user_path turns a path of FTP or the file manager into one on the card. It
// returns NULL with the reason in why if the path is not for them. With change set,
// folders that hold the settings are refused, too.
char *fs_user_path(Pool *p, const char *path, bool change, const char **why);
// fs_temp_name is a name in dir that nothing else has or gets, for a file that is not complete yet.
char *fs_temp_name(Pool *p, const char *dir);
bool fs_alias(const char *name); // has letters that FAT takes for others
bool fs_set_mtime(const char *path, time_t t);
char *fs_read_all(Pool *p, const char *path, size_t max, size_t *n); // NULL on errors
bool fs_save(const char *path, const void *d, size_t n); // whole or not at all
char *fs_load(Pool *p, const char *path, size_t max, size_t *n); // reads what fs_save wrote, even if it was interrupted
int fs_open_count(void);
bool fs_writing(void); // whether a file is open for writing
void fs_init(void);

enum { FS_LIST = 5000 };

// good_name says whether a visitor may use a name: not empty, no / or \, nothing
// that FAT would take for another file.
bool good_name(const char *name);
// same_name compares names as FAT does.
bool same_name(const char *a, const char *b);

const char *base_dir(void);    // sd:/hi
const char *private_dir(void); // sd:/hi/private, which FTP and the file manager never show
extern char base_path[256];
