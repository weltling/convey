// Copyright (c) 2019-2027 Anatol Belski
// SPDX-License-Identifier: BSD-2-Clause

#ifndef CONVEY_ENDPOINT_H
#define CONVEY_ENDPOINT_H

#include <string>

enum convey_transport {
	convey_tp_pipe,
	convey_tp_serial,
	convey_tp_tcp_client,
	convey_tp_tcp_server,
	convey_tp_unix_client,
	convey_tp_unix_server,
	convey_tp_pipe_server
};

struct convey_transport_spec {
	convey_transport kind;
	std::string host;
	std::string port;
	bool ok;
};

static convey_transport_spec convey_parse_transport(const std::string& spec)
{/*{{{*/
	convey_transport_spec r{convey_tp_pipe, "", "", true};

	const std::string tcp_pfx = "tcp:";
	const std::string tcpl_pfx = "tcp-listen:";
	const std::string unix_pfx = "unix:";
	const std::string unixl_pfx = "unix-listen:";
	const std::string pipel_pfx = "pipe-listen:";

	if (0 == spec.compare(0, tcpl_pfx.size(), tcpl_pfx)) {
		r.kind = convey_tp_tcp_server;
		r.port = spec.substr(tcpl_pfx.size());
		r.ok = !r.port.empty();
	} else if (0 == spec.compare(0, tcp_pfx.size(), tcp_pfx)) {
		r.kind = convey_tp_tcp_client;
		std::string hp = spec.substr(tcp_pfx.size());
		auto pos = hp.rfind(':');
		if (std::string::npos == pos || 0 == pos || pos + 1 == hp.size()) {
			r.ok = false;
		} else {
			r.host = hp.substr(0, pos);
			r.port = hp.substr(pos + 1);
		}
	} else if (0 == spec.compare(0, unixl_pfx.size(), unixl_pfx)) {
		r.kind = convey_tp_unix_server;
		r.host = spec.substr(unixl_pfx.size());
		r.ok = !r.host.empty();
	} else if (0 == spec.compare(0, unix_pfx.size(), unix_pfx)) {
		r.kind = convey_tp_unix_client;
		r.host = spec.substr(unix_pfx.size());
		r.ok = !r.host.empty();
	} else if (0 == spec.compare(0, pipel_pfx.size(), pipel_pfx)) {
		r.kind = convey_tp_pipe_server;
		r.host = spec.substr(pipel_pfx.size());
		r.ok = !r.host.empty();
	}

	return r;
}/*}}}*/

#endif
