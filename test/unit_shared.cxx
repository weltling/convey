// Copyright (c) 2019-2027 Anatol Belski
// SPDX-License-Identifier: BSD-2-Clause

#include "console.h"
#include "endpoint.h"
#include "session.h"
#include "unit.h"

int main()
{
	{
		convey_transport_spec s = convey_parse_transport("tcp:127.0.0.1:4445");
		EXPECT(s.ok);
		EXPECT(s.kind == convey_tp_tcp_client);
		EXPECT(s.host == "127.0.0.1");
		EXPECT(s.port == "4445");
	}
	{
		convey_transport_spec s = convey_parse_transport("tcp:server.local:22");
		EXPECT(s.ok);
		EXPECT(s.kind == convey_tp_tcp_client);
		EXPECT(s.host == "server.local");
		EXPECT(s.port == "22");
	}
	{
		convey_transport_spec s = convey_parse_transport("tcp-listen:5000");
		EXPECT(s.ok);
		EXPECT(s.kind == convey_tp_tcp_server);
		EXPECT(s.port == "5000");
	}
	{
		convey_transport_spec s = convey_parse_transport("\\\\.\\pipe\\kd0");
		EXPECT(s.ok);
		EXPECT(s.kind == convey_tp_pipe);
	}
	{
		convey_transport_spec s = convey_parse_transport("COM3");
		EXPECT(s.ok);
		EXPECT(s.kind == convey_tp_pipe);
	}
	{
		convey_transport_spec s = convey_parse_transport("tcp:");
		EXPECT(!s.ok);
		EXPECT(s.kind == convey_tp_tcp_client);
	}
	{
		convey_transport_spec s = convey_parse_transport("tcp:host");
		EXPECT(!s.ok);
	}
	{
		convey_transport_spec s = convey_parse_transport("tcp:host:");
		EXPECT(!s.ok);
	}
	{
		convey_transport_spec s = convey_parse_transport("tcp-listen:");
		EXPECT(!s.ok);
		EXPECT(s.kind == convey_tp_tcp_server);
	}
	{
		convey_transport_spec s = convey_parse_transport("unix:/tmp/convey.sock");
		EXPECT(s.ok);
		EXPECT(s.kind == convey_tp_unix_client);
		EXPECT(s.host == "/tmp/convey.sock");
	}
	{
		convey_transport_spec s = convey_parse_transport("unix-listen:C:\\tmp\\convey.sock");
		EXPECT(s.ok);
		EXPECT(s.kind == convey_tp_unix_server);
		EXPECT(s.host == "C:\\tmp\\convey.sock");
	}
	{
		convey_transport_spec s = convey_parse_transport("unix:");
		EXPECT(!s.ok);
		EXPECT(s.kind == convey_tp_unix_client);
	}
	{
		convey_transport_spec s = convey_parse_transport("unix-listen:");
		EXPECT(!s.ok);
		EXPECT(s.kind == convey_tp_unix_server);
	}
	{
		convey_transport_spec s = convey_parse_transport("pipe-listen:\\\\.\\pipe\\relay");
		EXPECT(s.ok);
		EXPECT(s.kind == convey_tp_pipe_server);
		EXPECT(s.host == "\\\\.\\pipe\\relay");
	}
	{
		convey_transport_spec s = convey_parse_transport("pipe-listen:");
		EXPECT(!s.ok);
		EXPECT(s.kind == convey_tp_pipe_server);
	}

	EXPECT(convey_trim_crlf("ab\r\n", 4) == 3);
	EXPECT(convey_trim_crlf("ab\n", 3) == 3);
	EXPECT(convey_trim_crlf("\r\n", 2) == 1);
	EXPECT(convey_trim_crlf("", 0) == 0);
	EXPECT(convey_trim_crlf("x", 1) == 1);

	{
		constexpr size_t chunk_size = 4096;
		std::string input;
		for (size_t i = 0; i < chunk_size / 2; ++i) {
			input += "x\n";
		}
		std::string encoded = convey_encode_eol(input.data(), input.size(), convey_eol_crlf, false);
		EXPECT(encoded.size() > chunk_size);
		EXPECT(convey_log_session_record(encoded.data(), encoded.size(), true) == "> " + encoded);
		EXPECT(convey_log_session_record("x\0y", 3, false) == std::string("< x\0y", 5));
	}

	EXPECT(convey_elapsed_stamp(999) == "[+00:00:00] ");
	EXPECT(convey_elapsed_stamp(83000) == "[+00:01:23] ");
	EXPECT(convey_elapsed_stamp(360000000) == "[+100:00:00] ");

	{
		size_t off = 0;
		std::string out;
		convey_hexdump("KD", 2, off, out);
		EXPECT(off == 2);
		EXPECT(out.find("00000000") != std::string::npos);
		EXPECT(out.find("4b 44") != std::string::npos);
		EXPECT(out.find("|KD|") != std::string::npos);
	}
	{
		size_t off = 0;
		std::string out;
		convey_hexdump("\x01" "A", 2, off, out);
		EXPECT(out.find("01 41") != std::string::npos);
		EXPECT(out.find("|.A|") != std::string::npos);
	}
	{
		size_t off = 0;
		std::string out;
		convey_hexdump("ab", 2, off, out);
		convey_hexdump("cd", 2, off, out);
		EXPECT(off == 4);
		EXPECT(out.find("00000002") != std::string::npos);
	}
	{
		bool esc = false;
		std::string cmds;
		char b[] = { 'h', 'i', 0x01, 'q', 'x' };
		auto n = convey_filter_escape(b, 5, esc, cmds, 0x01);
		EXPECT(n == 3);
		EXPECT(b[0] == 'h' && b[1] == 'i' && b[2] == 'x');
		EXPECT(cmds == "q");
		EXPECT(!esc);
	}
	{
		bool esc = false;
		std::string cmds;
		char b1[] = { 'a', 0x01 };
		auto n1 = convey_filter_escape(b1, 2, esc, cmds, 0x01);
		EXPECT(n1 == 1);
		EXPECT(esc);
		EXPECT(cmds.empty());
		char b2[] = { 'q' };
		auto n2 = convey_filter_escape(b2, 1, esc, cmds, 0x01);
		EXPECT(n2 == 0);
		EXPECT(!esc);
		EXPECT(cmds == "q");
	}
	{
		bool esc = false;
		std::string cmds;
		char b[] = { 'a', 0x1d, 'q', 0x01 };
		auto n = convey_filter_escape(b, 4, esc, cmds, 0x1d);
		EXPECT(n == 2);
		EXPECT(b[0] == 'a' && b[1] == 0x01);
		EXPECT(cmds == "q");
		EXPECT(convey_parse_escape("^A") == 0x01);
		EXPECT(convey_parse_escape("ctrl-]") == 0x1d);
		EXPECT(convey_parse_escape("C-a") == 0x01);
		EXPECT(convey_parse_escape("ctrl+b") == 0x02);
		EXPECT(convey_parse_escape("c+b") == 0x02);
		EXPECT(convey_parse_escape("nope") == -1);
	}
	{
		// Automatic mode removes only the trailing LF with --no-xterm.
		EXPECT(convey_encode_eol("a\r\nb", 4, convey_eol_auto, false) == std::string("a\r\nb", 4));
		EXPECT(convey_encode_eol("a\r\n", 3, convey_eol_auto, true) == std::string("a\r", 2));
		EXPECT(convey_encode_eol("a\r\nb\r\n", 6, convey_eol_auto, true) == std::string("a\r\nb\r", 5));
		EXPECT(convey_encode_eol("a\r\n", 3, convey_eol_raw, true) == std::string("a\r\n", 3));
		EXPECT(convey_encode_eol("a\r\nb\r\n", 6, convey_eol_lf, false) == std::string("a\nb\n", 4));
		EXPECT(convey_encode_eol("a\rb", 3, convey_eol_lf, false) == std::string("a\rb", 3));
		EXPECT(convey_encode_eol("a\nb\r\n", 5, convey_eol_crlf, false) == std::string("a\r\nb\r\n", 6));
		EXPECT(convey_encode_eol("a\r\n", 3, convey_eol_crlf, false) == std::string("a\r\n", 3));
	}
	{
		EXPECT(convey_backoff_next(300, 5000) == 600);
		EXPECT(convey_backoff_next(600, 5000) == 1200);
		EXPECT(convey_backoff_next(3000, 5000) == 5000);
		EXPECT(convey_backoff_next(5000, 5000) == 5000);
	}
	{
		std::string out;
		EXPECT(convey_unescape("abc", out) && out == "abc");
		out.clear(); EXPECT(convey_unescape("a\\r\\nb", out) && out == "a\r\nb");
		out.clear(); EXPECT(convey_unescape("\\x41", out) && out == "A");
		out.clear(); EXPECT(convey_unescape("\\x1b", out) && out == "\x1b");
		out.clear(); EXPECT(convey_unescape("\\q", out) && out == "q");
		out.clear(); EXPECT(!convey_unescape("\\xZZ", out));
	}

	return unit_result();
}
