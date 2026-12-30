// Copyright (c) 2019-2027 Anatol Belski
// SPDX-License-Identifier: BSD-2-Clause

#ifndef CONVEY_POSIX_SERIAL_H
#define CONVEY_POSIX_SERIAL_H

#include <cerrno>
#include <sys/ioctl.h>
#include <termios.h>

#include "console.h"

#ifdef __linux__
bool convey_linux_baud(int fd, unsigned rate);
#endif

struct convey_serial_options {
	unsigned baud = 115200;
	unsigned byte_size = 8;
	unsigned break_ms = 300;
	unsigned reset_ms = 120;
	std::string parity = "no";
	std::string stop_bits = "1";
	std::string flow_control = "none";
	std::string dtr;
	std::string rts;
};

inline bool convey_line_set(int fd, int bits, bool enabled)
{
	return ioctl(fd, enabled ? TIOCMBIS : TIOCMBIC, &bits) == 0;
}

inline bool convey_serial_setup(int fd, const convey_serial_options& options)
{
	termios attrs{};
	if (tcgetattr(fd, &attrs) < 0) return false;
	cfmakeraw(&attrs);
	attrs.c_cflag |= CLOCAL | CREAD;
	attrs.c_cflag &= ~(CSIZE | PARENB | PARODD | CSTOPB | CRTSCTS);
	attrs.c_iflag &= ~(IXON | IXOFF | IXANY);
#ifdef CMSPAR
	attrs.c_cflag &= ~CMSPAR;
#endif
#if defined(CDTR_IFLOW) && defined(CDSR_OFLOW)
	attrs.c_cflag &= ~(CDTR_IFLOW | CDSR_OFLOW);
#endif
	switch (options.byte_size) {
	case 5: attrs.c_cflag |= CS5; break;
	case 6: attrs.c_cflag |= CS6; break;
	case 7: attrs.c_cflag |= CS7; break;
	case 8: attrs.c_cflag |= CS8; break;
	default: errno = EINVAL; return false;
	}
	if (options.parity != "no") {
		attrs.c_cflag |= PARENB;
		attrs.c_iflag |= INPCK;
		if (options.parity == "odd" || options.parity == "mark") attrs.c_cflag |= PARODD;
		if (options.parity == "mark" || options.parity == "space") {
#ifdef CMSPAR
			attrs.c_cflag |= CMSPAR;
#else
			errno = ENOTSUP;
			return false;
#endif
		}
	}
	if (options.stop_bits != "1") attrs.c_cflag |= CSTOPB;
	if (options.flow_control == "rts/cts") attrs.c_cflag |= CRTSCTS;
	if (options.flow_control == "xon/xoff") attrs.c_iflag |= IXON | IXOFF;
	if (options.flow_control == "dsr/dtr") {
#if defined(CDTR_IFLOW) && defined(CDSR_OFLOW)
		attrs.c_cflag |= CDTR_IFLOW | CDSR_OFLOW;
#else
		errno = ENOTSUP;
		return false;
#endif
	}
	attrs.c_cc[VMIN] = 1;
	attrs.c_cc[VTIME] = 0;

#ifdef __linux__
	const struct { unsigned rate; speed_t code; } rates[] = {
		{50, B50}, {75, B75}, {110, B110}, {134, B134}, {150, B150}, {200, B200},
		{300, B300}, {600, B600}, {1200, B1200}, {1800, B1800}, {2400, B2400},
		{4800, B4800}, {9600, B9600}, {19200, B19200}, {38400, B38400},
		{57600, B57600}, {115200, B115200}, {230400, B230400}, {460800, B460800},
		{500000, B500000}, {576000, B576000}, {921600, B921600}, {1000000, B1000000},
		{1152000, B1152000}, {1500000, B1500000}, {2000000, B2000000},
		{2500000, B2500000}, {3000000, B3000000}, {3500000, B3500000}, {4000000, B4000000}
	};
	for (const auto& rate : rates) {
		if (rate.rate == options.baud) {
			return cfsetispeed(&attrs, rate.code) == 0 && cfsetospeed(&attrs, rate.code) == 0
				&& tcsetattr(fd, TCSANOW, &attrs) == 0;
		}
	}
	return tcsetattr(fd, TCSANOW, &attrs) == 0 && convey_linux_baud(fd, options.baud);
#else
	return cfsetispeed(&attrs, options.baud) == 0 && cfsetospeed(&attrs, options.baud) == 0
		&& tcsetattr(fd, TCSANOW, &attrs) == 0;
#endif
}

#endif
