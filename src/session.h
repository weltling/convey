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

#endif
