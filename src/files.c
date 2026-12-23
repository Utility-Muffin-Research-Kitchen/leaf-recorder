/* SPDX-License-Identifier: MIT */
#include "files.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/statvfs.h>
#include <unistd.h>

bool name_with(char *out, size_t size, const char *path, const char *tail, const char *ext)
{
	size_t n = strlen(path);

	if (n < 5 || strcmp(path + n - 4, ".mkv") || path[n - 5] == '/')
		return false;
	return snprintf(out, size, "%.*s%s%s", (int)(n - 4), path, tail, ext) < (int)size;
}

static bool folder_of(const char *path, char *out, size_t size)
{
	const char *slash = strrchr(path, '/');

	if (!slash)
		return snprintf(out, size, ".") < (int)size;
	return snprintf(out, size, "%.*s/", (int)(slash - path), path) < (int)size;
}

int64_t room_at(const char *path)
{
	char dir[4096];
	struct statvfs s;

	if (!folder_of(path, dir, sizeof(dir)) || statvfs(dir, &s))
		return -1;
	return (int64_t)s.f_bavail * (int64_t)s.f_frsize;
}

int sync_file(int fd)
{
	int r;

	do
		r = fdatasync(fd);
	while (r && errno == EINTR);
	return r;
}

int sync_folder_of(const char *path)
{
	char dir[4096];
	int fd, r;

	if (!folder_of(path, dir, sizeof(dir)))
		return -1;
	fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	r = fsync(fd);
	close(fd);
	return r;
}
