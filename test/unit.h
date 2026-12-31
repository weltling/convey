// Copyright (c) 2019-2027 Anatol Belski
// SPDX-License-Identifier: BSD-2-Clause

#ifndef CONVEY_TEST_UNIT_H
#define CONVEY_TEST_UNIT_H

#include <iostream>

static int g_fail = 0;
#define EXPECT(c) do { \
	if (!(c)) { std::cerr << "FAIL: " #c << std::endl; ++g_fail; } \
	else { std::cout << "PASS: " #c << std::endl; } \
} while (0)

static int unit_result()
{
	if (g_fail) {
		std::cerr << g_fail << " unit test(s) failed." << std::endl;
		return 1;
	}
	std::cout << "All unit tests passed." << std::endl;
	return 0;
}

#endif
