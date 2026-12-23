/* SPDX-License-Identifier: MIT */
#ifndef LR_FILES_H
#define LR_FILES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* "a/b.mkv" with "-2" becomes "a/b-2.mkv", and with "" and ".mp4" "a/b.mp4".
 * False when it doesn't fit or path doesn't end in .mkv. */
bool name_with(char *out, size_t size, const char *path, const char *tail, const char *ext);

/* Bytes free where path is; -1: can't tell */
int64_t room_at(const char *path);

/* Gets a finished file onto the card, and the folder that names it */
int sync_file(int fd);
int sync_folder_of(const char *path);

#endif
