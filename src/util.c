/* SPDX-License-Identifier: MIT */
#include "util.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

int64_t now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * NS_PER_SEC + t.tv_nsec;
}

void stand_back(void)
{
	setpriority(PRIO_PROCESS, 0, 10);
}

static FILE *lines;	/* where say() writes, once it is set apart */

bool say_alone(void)
{
	int fd = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);

	lines = fd < 0 ? NULL : fdopen(fd, "w");
	return lines && dup2(STDERR_FILENO, STDOUT_FILENO) >= 0;
}

static void line(FILE *f, const char *prefix, const char *fmt, va_list ap)
{
	char buf[1024];

	vsnprintf(buf, sizeof(buf), fmt, ap);
	fprintf(f, "%s%s\n", prefix, buf);
	fflush(f);
}

void note(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	line(stderr, "leaf-recorder: ", fmt, ap);
	va_end(ap);
}

void say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	line(lines ? lines : stdout, "", fmt, ap);
	va_end(ap);
}
