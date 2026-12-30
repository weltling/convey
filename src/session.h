// Copyright (c) 2019-2027 Anatol Belski
// SPDX-License-Identifier: BSD-2-Clause

#ifndef CONVEY_SESSION_H
#define CONVEY_SESSION_H

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <ostream>
#include <string>

struct convey_console_options {
	double pipe_poll = 0;
	bool wait = false;
	bool reconnect = false;
	uint32_t max_retries = 0;
	bool read_only = false;
	std::string log_recv_path;
	bool log_append = false;
};

inline size_t convey_backoff_next(size_t step, size_t cap)
{
	return step > cap / 2 ? cap : step * 2;
}

class convey_connection_retry {
	const convey_console_options& options;
	bool reconnecting;
	unsigned attempts = 0;
	size_t step = 300;

public:
	convey_connection_retry(const convey_console_options& opts, bool reconnect)
		: options(opts), reconnecting(reconnect) {}

	bool retry_after_failure(double elapsed_seconds)
	{
		if (reconnecting) {
			return !options.max_retries || ++attempts < options.max_retries;
		}
		return options.wait || elapsed_seconds < options.pipe_poll;
	}

	size_t delay() const { return step; }
	void advance() { step = convey_backoff_next(step, 5000); }
};

struct convey_session_outcome {
	int exit_code;
	bool reconnectable;
};

template <typename RunSession>
int convey_run_sessions(bool reconnect, RunSession run)
{
	for (bool reconnecting = false;; reconnecting = true) {
		convey_session_outcome result = run(reconnecting);
		if (!result.reconnectable || !reconnect) {
			return result.exit_code;
		}
	}
}

inline size_t convey_filter_escape(char* buf, size_t bytes, bool& esc_pending, std::string& cmds, char esc)
{
	size_t out = 0;
	for (size_t i = 0; i < bytes; ++i) {
		char c = buf[i];
		if (esc_pending) {
			esc_pending = false;
			cmds.push_back(c);
		} else if (esc == c) {
			esc_pending = true;
		} else {
			buf[out++] = c;
		}
	}
	return out;
}

inline void convey_session_keys(std::ostream& out, const char* newline,
		std::initializer_list<const char*> extra = {})
{
	out << "Session commands. The escape key is Ctrl+A by default." << newline
		<< "Press the escape key then one of these keys." << newline
		<< "  q   quit" << newline;
	for (const char* key : extra) {
		out << key << newline;
	}
	out << "  ?   show this list" << newline;
}

template <typename Count, typename Log, typename Display>
bool convey_receive_bytes(const char* bytes, Count count, Log log, Display display)
{
	return log(bytes, count) && display(bytes, count);
}

#endif
