// Copyright (c) 2019-2027 Anatol Belski
// SPDX-License-Identifier: BSD-2-Clause

#include "cli.h"

#ifndef CONVEY_VERSION
#include "config.h"
#define CONVEY_VERSION VERSION
#endif

int main(int argc, char** argv)
{
	convey_cli cli(convey_platform_description(), CONVEY_VERSION);
	return convey_platform_run(cli, argc, argv);
}
