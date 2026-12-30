// Copyright (c) 2019-2027 Anatol Belski
// SPDX-License-Identifier: BSD-2-Clause

#ifdef __linux__
#include <sys/ioctl.h>
#include <asm/termbits.h>
#include <asm/ioctls.h>

// The kernel termios2 type cannot be included alongside the libc termios type.
bool convey_linux_baud(int fd, unsigned rate)
{
	termios2 attrs{};
	if (ioctl(fd, TCGETS2, &attrs) < 0) return false;
	attrs.c_cflag &= ~(CBAUD | CIBAUD);
	attrs.c_cflag |= BOTHER;
	attrs.c_ispeed = attrs.c_ospeed = rate;
	return ioctl(fd, TCSETS2, &attrs) == 0;
}
#endif
