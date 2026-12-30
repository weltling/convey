// Copyright (c) 2019-2027 Anatol Belski
// SPDX-License-Identifier: BSD-2-Clause

#include <fcntl.h>
#include <glob.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#include "cli.h"
#include "console.h"
#include "endpoint.h"
#include "posix_serial.h"

using convey_clock = std::chrono::steady_clock;
static auto automation_deadline = convey_clock::time_point::max();

static bool convey_timed_out()
{
	return convey_clock::now() >= automation_deadline;
}

class convey_fd {
	int fd;

public:
	explicit convey_fd(int value) : fd(value) {}
	~convey_fd() { if (fd >= 0) close(fd); }
	convey_fd(const convey_fd&) = delete;
	convey_fd& operator=(const convey_fd&) = delete;
	int get() const { return fd; }
	int release() { return std::exchange(fd, -1); }
	void reset(int value = -1)
	{
		if (fd >= 0) close(fd);
		fd = value;
	}
};

static volatile sig_atomic_t stop_signal = 0;
static volatile sig_atomic_t signal_write = -1;

static void convey_stop(int sig)
{
	int saved = errno;
	stop_signal = sig;
	const char byte = 0;
	write(signal_write, &byte, 1);
	errno = saved;
}

static int convey_poll(pollfd* fds, nfds_t count, int timeout)
{
	auto deadline = timeout < 0 ? convey_clock::time_point::max()
		: convey_clock::now() + std::chrono::milliseconds(timeout);
	while (!stop_signal) {
		auto left = std::min(deadline, automation_deadline);
		int ms = -1;
		if (left != convey_clock::time_point::max()) {
			auto duration = std::chrono::ceil<std::chrono::milliseconds>(left - convey_clock::now()).count();
			ms = static_cast<int>(std::clamp<int64_t>(duration, 0, std::numeric_limits<int>::max()));
		}
		int rc = poll(fds, count, ms);
		if (rc >= 0 || errno != EINTR) return rc;
	}
	return 0;
}

static int convey_error(const char* action)
{
	int error = errno;
	std::cerr << "convey: " << action << ": " << std::strerror(error) << '\n';
	return 1;
}

class convey_terminal {
	termios original{};
	bool active = false;

public:
	bool setup(bool no_xterm)
	{
		if (!isatty(STDIN_FILENO)) {
			return true;
		}
		if (tcgetattr(STDIN_FILENO, &original) < 0) {
			return false;
		}
		termios mode = original;
		cfmakeraw(&mode);
		mode.c_oflag = original.c_oflag;
		if (no_xterm) mode.c_lflag |= original.c_lflag & ISIG;
		active = 0 == tcsetattr(STDIN_FILENO, TCSANOW, &mode);
		return active;
	}

	~convey_terminal()
	{
		if (active && tcsetattr(STDIN_FILENO, TCSANOW, &original) < 0) {
			convey_error("restore terminal mode");
		}
	}
};

static bool convey_socket_transport(convey_transport kind)
{
	return kind != convey_tp_serial;
}

static int convey_tcp_options(int fd)
{
	int enabled = 1;
	if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof enabled) < 0
			|| setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &enabled, sizeof enabled) < 0) {
		return -1;
	}
#if defined(TCP_KEEPIDLE) && defined(TCP_KEEPINTVL)
	int idle = 30, interval = 5;
	if (setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle) < 0
			|| setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof interval) < 0) {
		return -1;
	}
#endif
	return 0;
}

struct convey_listener {
	convey_fd fd{-1};
	std::string path;
	struct stat identity{};

	~convey_listener()
	{
		struct stat current;
		if (!path.empty() && lstat(path.c_str(), &current) == 0
				&& S_ISSOCK(current.st_mode) && current.st_dev == identity.st_dev && current.st_ino == identity.st_ino
				&& unlink(path.c_str()) < 0 && errno != ENOENT) {
			convey_error("remove Unix listener path");
		}
	}
};

static sockaddr_un convey_unix_address(const std::string& path)
{
	sockaddr_un address{};
	address.sun_family = AF_UNIX;
#ifdef __FreeBSD__
	address.sun_len = sizeof address;
#endif
	std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
	return address;
}

static bool convey_listen(const convey_transport_spec& target, convey_listener& listener, std::string& error)
{
	if (target.kind == convey_tp_unix_server) {
		auto address = convey_unix_address(target.host);
		convey_fd sock(socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
		if (sock.get() < 0 || bind(sock.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address) < 0
				|| lstat(target.host.c_str(), &listener.identity) < 0) {
			error = std::strerror(errno);
			return false;
		}
		if (!S_ISSOCK(listener.identity.st_mode)) {
			error = "Unix listener path was replaced during setup";
			return false;
		}
		listener.path = target.host;
		if (listen(sock.get(), 1) < 0) {
			error = std::strerror(errno);
			return false;
		}
		listener.fd.reset(sock.release());
		return true;
	}
	addrinfo hints{}, *addresses = nullptr;
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_PASSIVE;
	int rc = getaddrinfo(nullptr, target.port.c_str(), &hints, &addresses);
	if (rc) {
		error = EAI_SYSTEM == rc ? std::strerror(errno) : gai_strerror(rc);
		return false;
	}
	std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> results(addresses, freeaddrinfo);
	for (int family : {AF_INET6, AF_INET}) {
		for (addrinfo* addr = results.get(); addr; addr = addr->ai_next) {
			if (addr->ai_family != family) continue;
			convey_fd sock(socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, addr->ai_protocol));
			int enabled = 1, disabled = 0;
			if (sock.get() >= 0
					&& setsockopt(sock.get(), SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof enabled) == 0
					&& (family != AF_INET6 || setsockopt(sock.get(), IPPROTO_IPV6, IPV6_V6ONLY, &disabled, sizeof disabled) == 0)
					&& bind(sock.get(), addr->ai_addr, addr->ai_addrlen) == 0 && listen(sock.get(), 1) == 0) {
				listener.fd.reset(sock.release());
				return true;
			}
			error = std::strerror(errno);
		}
	}
	return false;
}

static int convey_accept(const convey_transport_spec& target, convey_listener& listener,
		int signal_fd, int ms, std::string& error)
{
	if (listener.fd.get() < 0 && !convey_listen(target, listener, error)) return -1;
	pollfd fds[] = {{listener.fd.get(), POLLIN, 0}, {signal_fd, POLLIN, 0}};
	int rc = convey_poll(fds, 2, ms);
	if (rc <= 0 || stop_signal || convey_timed_out()) {
		error = rc < 0 ? std::strerror(errno) : "accept timed out";
		return -1;
	}
	convey_fd peer(accept4(listener.fd.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
	if (peer.get() < 0 || (target.kind == convey_tp_tcp_server && convey_tcp_options(peer.get()) < 0)) {
		error = std::strerror(errno);
		return -1;
	}
	return peer.release();
}

static int convey_try_address(const sockaddr* address, socklen_t len, int protocol, int signal_fd, int ms)
{
	convey_fd sock(socket(address->sa_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol));
	if (sock.get() < 0) {
		return -1;
	}
	if (connect(sock.get(), address, len) == 0) {
		return sock.release();
	}
	if (EINPROGRESS != errno) {
		return -1;
	}

	pollfd fds[] = {{sock.get(), POLLOUT, 0}, {signal_fd, POLLIN, 0}};
	int rc = convey_poll(fds, 2, ms);
	if (rc <= 0 || stop_signal) {
		if (stop_signal || rc == 0) {
			errno = stop_signal ? EINTR : ETIMEDOUT;
		}
		return -1;
	}
	int error;
	socklen_t size = sizeof error;
	if (getsockopt(sock.get(), SOL_SOCKET, SO_ERROR, &error, &size) < 0) {
		return -1;
	}
	if (error) {
		errno = error;
		return -1;
	}
	return sock.release();
}

static int convey_try_connect(const convey_transport_spec& target, convey_listener& listener,
		int signal_fd, int ms, std::string& error)
{
	if (target.kind == convey_tp_serial) {
		convey_fd serial(open(target.host.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK));
		if (serial.get() >= 0 && isatty(serial.get())) return serial.release();
		error = std::strerror(errno);
		return -1;
	}
	if (target.kind == convey_tp_tcp_server || target.kind == convey_tp_unix_server) {
		return convey_accept(target, listener, signal_fd, ms, error);
	}
	if (convey_tp_unix_client == target.kind) {
		auto address = convey_unix_address(target.host);
		int fd = convey_try_address(reinterpret_cast<const sockaddr*>(&address), sizeof address, 0, signal_fd, ms);
		if (fd < 0) {
			error = std::strerror(errno);
		}
		return fd;
	}

	addrinfo hints{}, *addresses = nullptr;
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	std::string host = target.host;
	if (host.size() > 2 && '[' == host.front() && ']' == host.back()) {
		host = host.substr(1, host.size() - 2);
	}
	int rc = getaddrinfo(host.c_str(), target.port.c_str(), &hints, &addresses);
	if (rc) {
		error = EAI_SYSTEM == rc ? std::strerror(errno) : gai_strerror(rc);
		return -1;
	}
	std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> results(addresses, freeaddrinfo);
	auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
	for (addrinfo* addr = results.get(); addr && !stop_signal && !convey_timed_out(); addr = addr->ai_next) {
		auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
		convey_fd fd(convey_try_address(addr->ai_addr, addr->ai_addrlen, addr->ai_protocol, signal_fd,
			static_cast<int>(std::max(left, std::chrono::milliseconds::zero()).count())));
		if (fd.get() >= 0 && convey_tcp_options(fd.get()) == 0) {
			return fd.release();
		}
		error = std::strerror(errno);
	}
	return -1;
}

static int convey_connect(const convey_transport_spec& target, const std::string& endpoint,
		convey_listener& listener, const convey_console_options& opts, bool reconnecting, int signal_fd)
{
	using clock = std::chrono::steady_clock;
	auto start = clock::now();
	bool bounded = !reconnecting && !opts.wait && opts.pipe_poll > 0;
	convey_connection_retry retry(opts, reconnecting);
	bool first = true;
	std::string error;
	while (!stop_signal && !convey_timed_out()) {
		double elapsed = std::chrono::duration<double>(clock::now() - start).count();
		double left = opts.pipe_poll - elapsed;
		if (!first && bounded && left <= 0) {
			break;
		}
		bool accepts = target.kind == convey_tp_tcp_server || target.kind == convey_tp_unix_server;
		int ms = bounded ? static_cast<int>(std::clamp(left * 1000, 0.0, 5000.0)) : accepts ? -1 : 5000;
		int fd = convey_try_connect(target, listener, signal_fd, ms, error);
		if (fd >= 0) {
			return fd;
		}
		elapsed = std::chrono::duration<double>(clock::now() - start).count();
		if (stop_signal || convey_timed_out() || !retry.retry_after_failure(elapsed)) {
			break;
		}
		if (first && !reconnecting) {
			std::cerr << "convey: waiting for '" << endpoint << "'\n";
		}
		first = false;
		left = opts.pipe_poll - elapsed;
		pollfd wake{signal_fd, POLLIN, 0};
		int delay = static_cast<int>(retry.delay());
		ms = bounded ? static_cast<int>(std::min(left * 1000, static_cast<double>(delay))) : delay;
		if (convey_poll(&wake, 1, ms) < 0 && !stop_signal) {
			convey_error("wait for endpoint");
			return -1;
		}
		retry.advance();
	}
	if (!stop_signal && !convey_timed_out()) {
		std::cerr << "convey: could not connect to '" << endpoint << "': " << error << '\n';
	}
	return -1;
}

static bool convey_write(int fd, const char* buf, size_t size)
{
	while (size && !stop_signal) {
		ssize_t n = write(fd, buf, size);
		if (n < 0 && EINTR == errno) {
			continue;
		}
		if (n <= 0) {
			if (n == 0) {
				errno = EIO;
			}
			return false;
		}
		buf += n;
		size -= static_cast<size_t>(n);
	}
	return !size;
}

enum class convey_session_result { quit, disconnected, socket_error, local_error };

struct convey_features {
	convey_serial_options serial;
	std::string log, log_send, send_file, send_init, timestamp_pattern;
	std::regex exit_pattern;
	std::vector<convey_expect_step> steps;
	unsigned send_delay = 0, exit_timeout = 0, expect_timeout = 0;
	char escape = '\x01';
	convey_eol eol = convey_eol_auto;
	convey_timestamp timestamp = convey_timestamp_off;
	bool iso8601 = false, hex = false, echo = false, no_xterm = false, verbose = false, have_exit = false;
};

struct convey_logs {
	convey_fd session{-1}, receive{-1}, send{-1};
	bool enabled = true;

	bool open_files(const convey_features& opts, const convey_console_options& shared)
	{
		const std::pair<convey_fd*, const std::string*> files[] = {
			{&session, &opts.log}, {&receive, &shared.log_recv_path}, {&send, &opts.log_send}
		};
		struct stat opened[3];
		size_t count = 0;
		for (const auto& file : files) {
			if (file.second->empty()) continue;
			file.first->reset(open(file.second->c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NONBLOCK, 0666));
			if (file.first->get() < 0 || fstat(file.first->get(), &opened[count]) < 0) {
				convey_error("open log");
				return false;
			}
			for (size_t i = 0; i < count; ++i) {
				if (opened[i].st_dev == opened[count].st_dev && opened[i].st_ino == opened[count].st_ino) {
					std::cerr << "convey: the log options must each use a different file\n";
					return false;
				}
			}
			++count;
		}
		if (!shared.log_append) {
			size_t index = 0;
			for (const auto& file : files) {
				if (file.first->get() < 0) continue;
				if (S_ISREG(opened[index++].st_mode) && ftruncate(file.first->get(), 0) < 0) {
					convey_error("truncate log");
					return false;
				}
			}
		}
		return true;
	}

	bool record(const char* data, size_t bytes, bool sent)
	{
		if (!enabled) return true;
		int raw = sent ? send.get() : receive.get();
		if (raw >= 0 && !convey_write(raw, data, bytes)) return false;
		if (session.get() < 0) return true;
		auto record = convey_log_session_record(data, bytes, sent);
		return convey_write(session.get(), record.data(), record.size());
	}

	void toggle()
	{
		if (session.get() < 0 && receive.get() < 0 && send.get() < 0) {
			char name[48];
			std::time_t now = std::time(nullptr);
			std::tm local;
			if (!localtime_r(&now, &local) || !std::strftime(name, sizeof name, "convey-%Y%m%d-%H%M%S.log", &local)) {
				std::cerr << "convey: could not format automatic log name\n";
				return;
			}
			session.reset(open(name, O_WRONLY | O_CREAT | O_EXCL | O_APPEND | O_CLOEXEC, 0666));
			if (session.get() < 0) {
				convey_error("open automatic log");
				return;
			}
			enabled = true;
			std::cerr << "convey: logging to " << name << '\n';
		} else {
			enabled = !enabled;
			std::cerr << "convey: logging " << (enabled ? "on" : "off") << '\n';
		}
	}
};

struct convey_automation {
	convey_clock::time_point start = convey_clock::now();
	convey_clock::time_point exit_at = convey_clock::time_point::max();
	convey_clock::time_point expect_at = convey_clock::time_point::max();
	std::string exit_input, expect_input;
	size_t step = 0;
	bool matched = false;

	explicit convey_automation(const convey_features& opts)
	{
		if (opts.have_exit && opts.exit_timeout) exit_at = start + std::chrono::seconds(opts.exit_timeout);
		if (!opts.steps.empty() && opts.expect_timeout) expect_at = start + std::chrono::seconds(opts.expect_timeout);
		update_deadline();
	}

	void update_deadline() const { automation_deadline = std::min(exit_at, expect_at); }

	void feed(const convey_features& opts, const char* buf, size_t size, bool read_only, std::string& output)
	{
		if (opts.have_exit && convey_match_feed(exit_input, opts.exit_pattern, buf, size)) {
			matched = true;
			std::cerr << "convey: --exit-on matched\n";
			return;
		}
		if (step < opts.steps.size() && convey_match_feed(expect_input, opts.steps[step].re, buf, size)) {
			if (!read_only) output += opts.steps[step].reply;
			++step;
			expect_input.clear();
			if (step == opts.steps.size()) {
				expect_at = convey_clock::time_point::max();
				update_deadline();
				std::cerr << "convey: expect sequence complete\n";
			}
		}
	}

	int exit_status(const convey_features& opts) const
	{
		if (matched) return 0;
		if (convey_timed_out()) {
			std::cerr << "convey: " << (exit_at <= expect_at ? "--exit-on" : "--expect sequence") << " timed out\n";
			return 2;
		}
		if ((opts.have_exit && !matched) || step < opts.steps.size()) {
			std::cerr << "convey: session ended before the requested match\n";
			return 1;
		}
		return 0;
	}
};

static void convey_append_stamp(std::string& out, const convey_features& opts, convey_clock::time_point start)
{
	if (opts.timestamp == convey_timestamp_elapsed) {
		auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(convey_clock::now() - start).count();
		out += convey_elapsed_stamp(static_cast<uint64_t>(ms));
		return;
	}
	std::time_t now = std::time(nullptr);
	std::tm local;
	char stamp[4096];
	if (localtime_r(&now, &local)) {
		if (opts.iso8601) {
			long minutes = std::abs(local.tm_gmtoff) / 60;
			size_t n = std::strftime(stamp, sizeof stamp, "[%Y-%m-%dT%H:%M:%S", &local);
			if (n) {
				std::snprintf(stamp + n, sizeof stamp - n, "%c%02ld:%02ld] ",
					local.tm_gmtoff < 0 ? '-' : '+', minutes / 60, minutes % 60);
				out += stamp;
				return;
			}
		} else {
			const char* pattern = opts.timestamp_pattern.empty() ? "[%H:%M:%S] " : opts.timestamp_pattern.c_str();
			if (std::strftime(stamp, sizeof stamp, pattern, &local)) {
				out += stamp;
				return;
			}
		}
	}
	std::cerr << "convey: could not format timestamp\n";
	out += "[timestamp unavailable] ";
}

struct convey_display_state {
	bool timestamps = false;
	size_t hex_offset = 0;
	convey_stamp_state stamp;
	uint64_t received = 0, sent = 0;
};

static bool convey_display(const char* data, size_t bytes, const convey_features& opts,
		convey_display_state& view, convey_clock::time_point start)
{
	std::string hex, stamped;
	if (opts.hex) {
		convey_hexdump(data, bytes, view.hex_offset, hex);
		data = hex.data();
		bytes = hex.size();
	}
	if (view.timestamps || view.stamp.after_cr) {
		convey_stamp_display(data, bytes, view.stamp, stamped, view.timestamps, [&](std::string& out) {
			convey_append_stamp(out, opts, start);
		});
		data = stamped.data();
		bytes = stamped.size();
	} else if (bytes) {
		view.stamp.at_line_start = data[bytes - 1] == '\n';
	}
	return convey_write(STDOUT_FILENO, data, bytes);
}

static bool convey_serial_line(int fd, int bits, const std::string& action, int signal_fd, unsigned delay)
{
	if (action.empty()) return true;
	if (!convey_line_set(fd, bits, action == "on")) return false;
	if (action == "pulse") {
		pollfd wake{signal_fd, POLLIN, 0};
		convey_poll(&wake, 1, static_cast<int>(std::min<unsigned>(delay, std::numeric_limits<int>::max())));
		return convey_line_set(fd, bits, true);
	}
	return true;
}

static void convey_posix_key_help(std::ostream& out)
{
	convey_session_keys(out, "\n", {
		"  b   send a serial BREAK", "  r   pulse the serial DTR line to reset",
		"  m   show the modem line status", "  h   toggle the hex view",
		"  t   toggle timestamps", "  e   toggle local echo", "  l   toggle logging",
		"  c   clear the screen", "  x   send a file", "  .   show connection status"
	});
}

class convey_file_send {
	std::string bytes;
	size_t offset = 0;
	size_t pending = 0;
	bool end_of_line = false;
	convey_clock::time_point resume = convey_clock::time_point::min();

public:
	bool active() const { return offset < bytes.size() || pending != 0; }

	void start(const std::string& path, const convey_features& opts, bool read_only)
	{
		if (read_only) {
			std::cerr << "convey: cannot send a file in read only mode\n";
			return;
		}
		if (active()) {
			std::cerr << "convey: a file send is already active\n";
			return;
		}
		convey_fd input(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
		if (input.get() < 0) {
			std::cerr << "convey: cannot open '" << path << "'\n";
			return;
		}
		struct stat file;
		if (fstat(input.get(), &file) < 0 || !S_ISREG(file.st_mode)) {
			std::cerr << "convey: expected a regular file at '" << path << "'\n";
			return;
		}
		std::string data;
		char buf[4096];
		while (!stop_signal) {
			ssize_t n = read(input.get(), buf, sizeof buf);
			if (n < 0 && errno == EINTR) continue;
			if (n < 0) {
				std::cerr << "convey: cannot read '" << path << "'\n";
				return;
			}
			if (!n) break;
			data.append(buf, static_cast<size_t>(n));
		}
		if (stop_signal) return;
		bytes = convey_encode_eol(data.data(), data.size(), opts.eol, opts.no_xterm);
		offset = 0;
		resume = convey_clock::time_point::min();
	}

	int fill(std::string& out, unsigned delay)
	{
		if (offset == bytes.size() || !out.empty()) return -1;
		auto now = convey_clock::now();
		if (now < resume) {
			auto ms = std::chrono::ceil<std::chrono::milliseconds>(resume - now).count();
			return static_cast<int>(std::min<int64_t>(ms, std::numeric_limits<int>::max()));
		}
		size_t count = std::min<size_t>(4096, bytes.size() - offset);
		end_of_line = false;
		if (delay) {
			const char* lf = static_cast<const char*>(std::memchr(bytes.data() + offset, '\n', count));
			if (lf) {
				count = static_cast<size_t>(lf - (bytes.data() + offset)) + 1;
				end_of_line = true;
			}
		}
		out.assign(bytes, offset, count);
		pending = count;
		offset += count;
		return -1;
	}

	void wrote(size_t count, unsigned delay)
	{
		if (!pending) return;
		pending -= std::min(pending, count);
		if (!pending && end_of_line) resume = convey_clock::now() + std::chrono::milliseconds(delay);
	}
};

static convey_session_result convey_session(int sock, int signal_fd, const convey_transport_spec& target,
		const std::string& endpoint, const convey_console_options& options, convey_features& opts,
		convey_logs& logs, convey_automation& automation, convey_display_state& view, bool& input_open,
		bool& file_sent)
{
	convey_terminal terminal;
	if (!terminal.setup(opts.no_xterm)) {
		convey_error("set terminal mode");
		return convey_session_result::local_error;
	}
	if (isatty(STDIN_FILENO)) {
		std::cerr << "convey: press Ctrl+" << static_cast<char>(opts.escape | 0x40) << " then ? for the list of commands\n";
	}
	char input[4096], received[4096];
	bool escape = false;
	bool prompt = false;
	std::string path, queued = options.read_only ? "" : opts.send_init;
	convey_file_send file;
	if (!file_sent && !opts.send_file.empty()) {
		file_sent = true;
		file.start(opts.send_file, opts, options.read_only);
	}
	bool serial = !convey_socket_transport(target.kind);
	auto connected = convey_clock::now();
	auto status = [&]() {
		bool tcp = target.kind == convey_tp_tcp_client || target.kind == convey_tp_tcp_server;
		const char* kind = serial ? "serial" : tcp ? "tcp" : "unix";
		std::cerr << "convey: " << kind << ' ' << endpoint << ", connected, hex " << (opts.hex ? "on" : "off")
			<< ", read only " << (options.read_only ? "on" : "off")
			<< ", rx " << view.received << ", tx " << view.sent << ", up "
			<< std::chrono::duration_cast<std::chrono::seconds>(convey_clock::now() - connected).count() << "s\n";
	};
	auto command = [&](char key) {
		switch (key) {
		case 'q': return false;
		case '?': convey_posix_key_help(std::cerr); break;
		case '.': status(); break;
		case 'h': opts.hex = !opts.hex; std::cerr << "convey: hex " << (opts.hex ? "on" : "off") << '\n'; break;
		case 't':
			view.timestamps = !view.timestamps;
			std::cerr << "convey: timestamps " << (view.timestamps ? "on" : "off") << '\n';
			break;
		case 'e': opts.echo = !opts.echo; std::cerr << "convey: local echo " << (opts.echo ? "on" : "off") << '\n'; break;
		case 'l': logs.toggle(); break;
		case 'c': if (isatty(STDOUT_FILENO) && !opts.no_xterm) std::cout << "\x1b[2J\x1b[3J\x1b[H" << std::flush; break;
		case 'x':
			if (options.read_only) {
				std::cerr << "convey: cannot send a file in read only mode\n";
			} else if (isatty(STDIN_FILENO)) {
				prompt = true;
				path.clear();
				std::cerr << "\nsend file: ";
			} else if (!opts.send_file.empty()) {
				file.start(opts.send_file, opts, false);
			} else {
				std::cerr << "convey: no file to send\n";
			}
			break;
		case 'm':
			if (!serial) {
				std::cerr << "convey: modem status is only supported on a serial port\n";
			} else {
				int bits;
				if (ioctl(sock, TIOCMGET, &bits) < 0) {
					convey_error("read modem line status");
				} else {
					std::cerr << "convey: modem cts " << ((bits & TIOCM_CTS) ? "on" : "off")
						<< ", dsr " << ((bits & TIOCM_DSR) ? "on" : "off")
						<< ", dcd " << ((bits & TIOCM_CAR) ? "on" : "off")
						<< ", ri " << ((bits & TIOCM_RNG) ? "on" : "off") << '\n';
				}
			}
			break;
		case 'b':
			if (!serial) {
				std::cerr << "convey: break is only supported on a serial port\n";
			} else if (ioctl(sock, TIOCSBRK) < 0) {
				convey_error("send serial break");
			} else {
				pollfd wake{signal_fd, POLLIN, 0};
				convey_poll(&wake, 1, static_cast<int>(std::min<unsigned>(opts.serial.break_ms, std::numeric_limits<int>::max())));
				if (ioctl(sock, TIOCCBRK) < 0) convey_error("clear serial break");
			}
			break;
		case 'r':
			if (!serial) {
				std::cerr << "convey: line control is only supported on a serial port\n";
			} else if (opts.serial.flow_control == "dsr/dtr") {
				std::cerr << "convey: DTR is controlled by hardware flow control\n";
			} else if (!convey_serial_line(sock, TIOCM_DTR, "pulse", signal_fd, opts.serial.reset_ms)) {
				convey_error("pulse DTR");
			}
			break;
		default: std::cerr << "convey: unknown session command. Press the escape key then ? for help.\n"; break;
		}
		return true;
	};
	auto write_received = [](int fd, const char* buf, size_t bytes, const char* action) {
		if (convey_write(fd, buf, bytes)) {
			return true;
		}
		if (!stop_signal) {
			convey_error(action);
		}
		return false;
	};
	auto log_bytes = [&](const char* buf, size_t bytes) {
		if (logs.record(buf, bytes, false)) return true;
		if (!stop_signal) convey_error("write receive log");
		return false;
	};
	auto display = [&](const char* buf, size_t bytes) {
		view.received += bytes;
		automation.feed(opts, buf, bytes, options.read_only, queued);
		if (automation.matched || convey_display(buf, bytes, opts, view, automation.start)) return true;
		if (!stop_signal) convey_error("write stdout");
		return false;
	};
	while (!stop_signal && !convey_timed_out()) {
		int timeout = file.fill(queued, opts.send_delay);
		pollfd fds[] = {
			{sock, static_cast<short>(POLLIN | (queued.empty() ? 0 : POLLOUT)), 0},
			{input_open && (queued.empty() || options.read_only) ? STDIN_FILENO : -1, POLLIN, 0},
			{signal_fd, POLLIN, 0}
		};
		int rc = convey_poll(fds, 3, timeout);
		if (stop_signal || convey_timed_out()) {
			break;
		}
		if (rc < 0) {
			convey_error("poll session");
			return convey_session_result::local_error;
		}
		if (fds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
			ssize_t n = read(sock, received, sizeof received);
			if (n == 0) {
				if (file.active()) std::cerr << "convey: send canceled: connection closed\n";
				return convey_session_result::disconnected;
			}
			if (n < 0 && EINTR != errno && EAGAIN != errno && EWOULDBLOCK != errno) {
				convey_error("receive console bytes");
				if (file.active()) std::cerr << "convey: send canceled: connection closed\n";
				return convey_session_result::socket_error;
			}
			if (n > 0 && !convey_receive_bytes(received, static_cast<size_t>(n), log_bytes, display)) {
				return convey_session_result::local_error;
			}
			if (automation.matched) return convey_session_result::quit;
		}
		if (fds[1].revents) {
			ssize_t n = read(STDIN_FILENO, input, sizeof input);
			if (n < 0 && EINTR != errno && EAGAIN != errno && EWOULDBLOCK != errno) {
				convey_error("read stdin");
				return convey_session_result::local_error;
			}
			if (n == 0) {
				input_open = false;
			}
			if (n > 0) {
				std::string commands;
				size_t len = static_cast<size_t>(n);
				if (!prompt) {
					len = convey_filter_escape(input, len, escape, commands, opts.escape);
					for (char c : commands) {
						if (!command(c)) return convey_session_result::quit;
					}
				}
				if (prompt) {
					for (size_t i = 0; i < len && prompt; ++i) {
						char c = input[i];
						if (c == '\r' || c == '\n') {
							std::cerr << '\n';
							if (!path.empty()) file.start(path, opts, options.read_only);
							prompt = false;
						} else if (c == '\x03' || c == '\x1b') {
							std::cerr << "\nconvey: file prompt canceled\n";
							prompt = false;
						} else if ((c == '\b' || c == '\x7f') && !path.empty()) {
							path.pop_back();
							std::cerr << "\b \b";
						} else if (static_cast<unsigned char>(c) >= 0x20 && c != '\x7f' && path.size() < 4096) {
							path.push_back(c);
							std::cerr << c;
						}
					}
				} else if (!options.read_only) {
					if (opts.echo) {
						std::string echo;
						for (size_t i = 0; i < len; ++i) echo += input[i] == '\r' ? "\r\n" : std::string(1, input[i]);
						if (!write_received(STDOUT_FILENO, echo.data(), echo.size(), "write local echo")) {
							return convey_session_result::local_error;
						}
					}
					queued += convey_encode_eol(input, len, opts.eol, opts.no_xterm);
				}
			}
		}
		if (!queued.empty() && (fds[0].revents & POLLOUT)) {
			ssize_t n = write(sock, queued.data(), queued.size());
			if (n < 0 && EINTR != errno && EAGAIN != errno && EWOULDBLOCK != errno) {
				convey_error("send console bytes");
				if (file.active()) std::cerr << "convey: send canceled: connection closed\n";
				return convey_session_result::socket_error;
			}
			if (n > 0) {
				if (!logs.record(queued.data(), static_cast<size_t>(n), true)) {
					if (!stop_signal) convey_error("write send log");
					return convey_session_result::local_error;
				}
				view.sent += static_cast<size_t>(n);
				file.wrote(static_cast<size_t>(n), opts.send_delay);
				queued.erase(0, static_cast<size_t>(n));
			}
		}
	}
	return convey_session_result::quit;
}

const char* convey_platform_description()
{
	return "IPC through a serial device, a TCP endpoint or a Unix socket.";
}

static bool convey_parse_endpoint(const std::string& endpoint, convey_transport_spec& out)
{
	out = convey_parse_transport(endpoint);
	if (out.kind == convey_tp_pipe && !endpoint.empty() && endpoint.front() == '/') {
		out.kind = convey_tp_serial;
		out.host = endpoint;
	}
	if (!out.ok || out.kind == convey_tp_pipe || out.kind == convey_tp_pipe_server) {
		std::cerr << "convey: unsupported endpoint '" << endpoint << "'. Use a serial device path, TCP or Unix socket.\n";
		return false;
	}
	if ((out.kind == convey_tp_unix_client || out.kind == convey_tp_unix_server)
			&& out.host.size() >= sizeof(sockaddr_un::sun_path)) {
		std::cerr << "convey: Unix socket path is too long\n";
		return false;
	}
	return true;
}

static int convey_print_ports()
{
	bool any = false;
	for (const char* pattern : {"/dev/ttyS[0-9]*", "/dev/ttyUSB[0-9]*", "/dev/ttyACM[0-9]*",
			"/dev/ttyAMA[0-9]*", "/dev/rfcomm[0-9]*", "/dev/cuaU[0-9]*", "/dev/cuau[0-9]*"}) {
		glob_t paths{};
		int rc = glob(pattern, GLOB_ERR, nullptr, &paths);
		if (rc && rc != GLOB_NOMATCH) {
			globfree(&paths);
			std::cerr << "convey: could not list serial devices matching " << pattern << '\n';
			return 1;
		}
		for (size_t i = 0; i < paths.gl_pathc; ++i) {
			std::string path = paths.gl_pathv[i];
			struct stat device;
			if (path.find('.', 5) == std::string::npos && stat(path.c_str(), &device) == 0 && S_ISCHR(device.st_mode)) {
				std::cout << path << '\n';
				any = true;
			}
		}
		globfree(&paths);
	}
	if (!any) std::cout << "No serial ports found.\n";
	return 0;
}

static int convey_relay(const std::vector<std::string>& specs, int signal_fd, bool verbose)
{
	convey_listener listeners[2];
	convey_fd endpoints[] = {convey_fd(-1), convey_fd(-1)};
	convey_console_options options;
	for (size_t i = 0; i < 2; ++i) {
		convey_transport_spec target{};
		if (!convey_parse_endpoint(specs[i], target)) return 1;
		if (verbose) std::cerr << "convey: opening relay endpoint '" << specs[i] << "'\n";
		endpoints[i].reset(convey_connect(target, specs[i], listeners[i], options, false, signal_fd));
		if (endpoints[i].get() < 0) return stop_signal ? 128 + stop_signal : 1;
	}
	std::string queued[2];
	while (!stop_signal) {
		pollfd fds[] = {{endpoints[0].get(), 0, 0}, {endpoints[1].get(), 0, 0}, {signal_fd, POLLIN, 0}};
		for (size_t i = 0; i < 2; ++i) {
			fds[i].events = static_cast<short>((queued[1 - i].empty() ? POLLIN : 0)
				| (!queued[i].empty() ? POLLOUT : 0));
			if (!fds[i].events) fds[i].fd = -1;
		}
		if (convey_poll(fds, 3, -1) < 0) return convey_error("poll relay");
		if (stop_signal) break;
		for (size_t i = 0; i < 2; ++i) {
			if (queued[1 - i].empty() && (fds[i].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
				char buf[4096];
				ssize_t n = read(endpoints[i].get(), buf, sizeof buf);
				if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
					return convey_error("read relay endpoint");
				}
				if (n == 0) return 1;
				if (n > 0) queued[1 - i].assign(buf, static_cast<size_t>(n));
			}
			if (!queued[i].empty() && (fds[i].revents & (POLLOUT | POLLHUP | POLLERR | POLLNVAL))) {
				ssize_t n = write(endpoints[i].get(), queued[i].data(), queued[i].size());
				if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
					return convey_error("write relay endpoint");
				}
				if (n > 0) queued[i].erase(0, static_cast<size_t>(n));
			}
		}
	}
	return stop_signal ? 128 + stop_signal : 1;
}

int convey_platform_run(convey_cli& cli, int argc, char** argv)
{
	auto& app = cli.app;
	convey_features features;
	auto& serial = features.serial;
	std::string device;
	std::vector<std::string> relay;
	bool list_ports = false;
	convey_automation_cli automation_args;
	convey_display_cli display;
	app.usage("Usage: convey [options] /dev/<serial device>\n"
		"       convey [options] tcp:<host>:<port>\n"
		"       convey [options] tcp-listen:<port>\n"
		"       convey [options] unix:<path>\n"
		"       convey [options] unix-listen:<path>\n"
		"       convey --relay <endpoint A> <endpoint B>");
	app.add_option("-d,--dev", device, "Path to the serial device.")->group("Connection")->type_name("PATH");
	cli.add_connection_options()->check(CLI::NonNegativeNumber);
	app.add_flag("--list-serial-ports", list_ports, "List available serial ports and exit.")->group("Connection");
	automation_args.add_options(app);
	app.add_option("-b,--baud", serial.baud, "Baud rate in bps for serial, a standard or custom rate the device supports.")->group("Serial")->capture_default_str()->type_name("RATE")->check(CLI::PositiveNumber);
	app.add_option("--byte-size", serial.byte_size, "The number of bits in a byte.")->group("Serial")->capture_default_str()->type_name("BITS")->check(CLI::Range(5u, 8u));
	app.add_option("--parity", serial.parity, "Parity scheme: even, mark, no, odd, space.")->group("Serial")->capture_default_str()->type_name("SCHEME")
		->transform(CLI::IsMember({"even", "mark", "no", "odd", "space"}, CLI::ignore_case).description(""));
	app.add_option("--stop-bits", serial.stop_bits, "Stop bits: 1, 1.5, 2.")->group("Serial")->capture_default_str()->type_name("BITS")
		->check(CLI::IsMember({"1", "1.5", "2"}).description(""));
	app.add_option("--break-ms", serial.break_ms, "How long the ctrl-a b serial BREAK is held, in ms.")->group("Serial")->capture_default_str()->type_name("MS");
	app.add_option("--reset-ms", serial.reset_ms, "How long a DTR or RTS pulse deasserts the line, in ms.")->group("Serial")->capture_default_str()->type_name("MS");
	app.add_option("--flow-control", serial.flow_control, "Flow control: none, xon/xoff, rts/cts, dsr/dtr.")->group("Serial")->capture_default_str()->type_name("MODE")
		->transform(CLI::IsMember({"none", "xon/xoff", "rts/cts", "dsr/dtr"}, CLI::ignore_case).description(""));
	app.add_option("--dtr", serial.dtr, "Set the serial DTR line: on, off, pulse.")->group("Serial")->type_name("STATE")
		->transform(CLI::IsMember({"on", "off", "pulse"}, CLI::ignore_case).description(""));
	app.add_option("--rts", serial.rts, "Set the serial RTS line: on, off, pulse.")->group("Serial")->type_name("STATE")
		->transform(CLI::IsMember({"on", "off", "pulse"}, CLI::ignore_case).description(""));
	app.add_option("--relay", relay, "Relay raw bytes between two endpoints A and B, no console.")->group("Relay")->type_name("A B")->expected(2)->allow_extra_args(false);
	app.add_option("--log", features.log, "Log the full session into one file with direction markers.")->group("Logging")->type_name("FILE");
	cli.add_receive_log();
	app.add_option("--log-send", features.log_send, "Log only the sent stream to a file.")->group("Logging")->type_name("FILE");
	cli.add_log_append();
	app.add_flag("--no-xterm", features.no_xterm, "Disable terminal escape output and let Ctrl+C quit.")->group("General");
	cli.add_read_only();
	display.add_options(app);
	cli.add_help_options();
	app.add_flag("-v,--verbose", features.verbose, "Print some additional messages.")->group("General");
	auto setup = cli.parse(argc, argv);
	if (convey_setup_ok != setup) {
		return convey_setup_exit_ok == setup ? 0 : 1;
	}
	if (cli.help_keys) {
		convey_posix_key_help(std::cout);
		return 0;
	}
	if (list_ports) return convey_print_ports();

	const auto& opts = cli.options;
	if (!std::isfinite(opts.pipe_poll)) {
		std::cerr << "convey: --poll must be a finite number of seconds\n";
		return 1;
	}
	int signals[2];
	if (pipe2(signals, O_NONBLOCK | O_CLOEXEC) < 0) {
		return convey_error("create signal pipe");
	}
	convey_fd signal_reader(signals[0]), signal_writer(signals[1]);
	signal_write = signal_writer.get();
	struct sigaction action{};
	sigemptyset(&action.sa_mask);
	action.sa_handler = convey_stop;
	if (sigaction(SIGINT, &action, nullptr) < 0 || sigaction(SIGTERM, &action, nullptr) < 0) {
		return convey_error("install signal handler");
	}
	action.sa_handler = SIG_IGN;
	if (sigaction(SIGPIPE, &action, nullptr) < 0) {
		return convey_error("ignore SIGPIPE");
	}
	if (!relay.empty()) return convey_relay(relay, signal_reader.get(), features.verbose);

	const auto& endpoint = device.empty() ? cli.target : device;
	convey_transport_spec target{};
	if (!convey_parse_endpoint(endpoint, target)) return 1;
	if (target.kind == convey_tp_serial) {
		if ((serial.stop_bits == "1.5" && serial.byte_size != 5) || (serial.stop_bits == "2" && serial.byte_size == 5)) {
			std::cerr << "convey: serial ports use 1.5 stop bits with 5 data bits, or 2 stop bits with 6 to 8 data bits\n";
			return 1;
		}
		if ((!serial.dtr.empty() && serial.flow_control == "dsr/dtr") || (!serial.rts.empty() && serial.flow_control == "rts/cts")) {
			std::cerr << "convey: the requested line is controlled by hardware flow control\n";
			return 1;
		}
	}
	if (!display.decode(features.timestamp, features.iso8601, features.timestamp_pattern, features.eol, features.escape)
			|| !automation_args.decode(features.send_init, features.exit_pattern, features.steps)) {
		return 1;
	}
	features.hex = display.hex;
	features.echo = display.local_echo;
	features.have_exit = !automation_args.pattern.empty();
	features.exit_timeout = automation_args.exit_timeout;
	features.expect_timeout = automation_args.expect_timeout;
	features.send_file = std::move(automation_args.send_file);
	features.send_delay = automation_args.send_delay;

	convey_logs logs;
	if (!logs.open_files(features, opts)) return 1;
	convey_automation automation(features);
	convey_display_state view;
	view.timestamps = features.timestamp != convey_timestamp_off;
	convey_listener listener;
	bool input_open = true, file_sent = false;
	return convey_run_sessions(opts.reconnect, [&](bool reconnecting) -> convey_session_outcome {
		if (stop_signal) {
			return {128 + static_cast<int>(stop_signal), false};
		}
		if (reconnecting) {
			std::cerr << "convey: reconnecting...\n";
		}
		if (features.verbose) std::cerr << "convey: opening '" << endpoint << "'\n";
		convey_fd sock(convey_connect(target, endpoint, listener, opts, reconnecting, signal_reader.get()));
		if (sock.get() < 0) {
			if (stop_signal) return {128 + static_cast<int>(stop_signal), false};
			return {convey_timed_out() ? automation.exit_status(features) : 1, false};
		}
		if (target.kind == convey_tp_serial) {
			if (!convey_serial_setup(sock.get(), serial)) return {convey_error("configure serial port"), false};
			if (!convey_serial_line(sock.get(), TIOCM_DTR, serial.dtr, signal_reader.get(), serial.reset_ms)) {
				return {convey_error("apply DTR action"), false};
			}
			if (!convey_serial_line(sock.get(), TIOCM_RTS, serial.rts, signal_reader.get(), serial.reset_ms)) {
				return {convey_error("apply RTS action"), false};
			}
		}
		if (reconnecting) {
			std::cerr << "convey: reconnected\n";
		}
		auto result = convey_session(sock.get(), signal_reader.get(), target, endpoint, opts, features,
			logs, automation, view, input_open, file_sent);
		if (stop_signal) {
			return {128 + static_cast<int>(stop_signal), false};
		}
		switch (result) {
		case convey_session_result::disconnected: return {opts.reconnect ? 0 : automation.exit_status(features), true};
		case convey_session_result::socket_error: return {1, true};
		case convey_session_result::local_error: return {1, false};
		case convey_session_result::quit: return {automation.exit_status(features), false};
		}
		std::cerr << "convey: invalid session result\n";
		return {1, false};
	});
}
