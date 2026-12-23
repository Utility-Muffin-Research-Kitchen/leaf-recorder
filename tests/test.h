/* SPDX-License-Identifier: MIT */
#ifndef LR_TEST_H
#define LR_TEST_H

#include <stdio.h>
#include <stdlib.h>

extern int failures;

#define CHECK(ok, ...) do { \
	if (!(ok)) { \
		failures++; \
		printf("FAIL %s:%d: %s: ", __func__, __LINE__, #ok); \
		printf(" " __VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

#endif
