// Copyright (c) 2019-2027 Anatol Belski
// SPDX-License-Identifier: BSD-2-Clause

#ifndef CONVEY_CONSOLE_H
#define CONVEY_CONSOLE_H

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <regex>
#include <string>

enum convey_flow_control { convey_flow_control_none, convey_flow_control_xonxoff, convey_flow_control_rtscts, convey_flow_control_dsrdtr };
enum convey_eol { convey_eol_auto, convey_eol_raw, convey_eol_lf, convey_eol_crlf };
enum convey_timestamp { convey_timestamp_off, convey_timestamp_local, convey_timestamp_elapsed };
enum convey_line { convey_line_keep, convey_line_on, convey_line_off, convey_line_pulse };

inline size_t convey_trim_crlf(const char* buf, size_t bytes)
{
	return bytes >= 2 && buf[bytes - 2] == '\r' && buf[bytes - 1] == '\n' ? bytes - 1 : bytes;
}

inline std::string convey_encode_eol(const char* buf, size_t bytes, convey_eol mode, bool no_xterm)
{
	if (mode == convey_eol_auto || mode == convey_eol_raw) {
		return std::string(buf, mode == convey_eol_auto && no_xterm ? convey_trim_crlf(buf, bytes) : bytes);
	}
	std::string out;
	out.reserve(bytes);
	for (size_t i = 0; i < bytes; ++i) {
		if (mode == convey_eol_crlf && buf[i] == '\n' && (i == 0 || buf[i - 1] != '\r')) {
			out.push_back('\r');
		}
		if (mode != convey_eol_lf || buf[i] != '\r' || i + 1 == bytes || buf[i + 1] != '\n') {
			out.push_back(buf[i]);
		}
	}
	return out;
}

inline int convey_parse_escape(const std::string& s)
{
	std::string low = s;
	for (char& c : low) {
		c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
	char key;
	if (s.size() == 2 && s[0] == '^') {
		key = s[1];
	} else if (s.size() == 3 && low[0] == 'c' && (low[1] == '-' || low[1] == '+')) {
		key = s[2];
	} else if (s.size() == 6 && low.compare(0, 4, "ctrl") == 0 && (low[4] == '-' || low[4] == '+')) {
		key = s[5];
	} else {
		return -1;
	}
	int up = std::toupper(static_cast<unsigned char>(key));
	return up >= '@' && up <= '_' ? up & 0x1f : -1;
}

inline bool convey_unescape(const std::string& in, std::string& out)
{
	for (size_t i = 0; i < in.size(); ++i) {
		if (in[i] != '\\') {
			out.push_back(in[i]);
			continue;
		}
		if (++i >= in.size()) {
			out.push_back('\\');
			break;
		}
		switch (in[i]) {
		case 'r': out.push_back('\r'); break;
		case 'n': out.push_back('\n'); break;
		case 't': out.push_back('\t'); break;
		case '0': out.push_back('\0'); break;
		case '\\': out.push_back('\\'); break;
		case 'x': {
			auto hex = [](char c) -> int {
				if (c >= '0' && c <= '9') return c - '0';
				if (c >= 'a' && c <= 'f') return c - 'a' + 10;
				if (c >= 'A' && c <= 'F') return c - 'A' + 10;
				return -1;
			};
			if (i + 2 >= in.size()) return false;
			int hi = hex(in[i + 1]), lo = hex(in[i + 2]);
			if (hi < 0 || lo < 0) return false;
			out.push_back(static_cast<char>((hi << 4) | lo));
			i += 2;
			break;
		}
		default: out.push_back(in[i]); break;
		}
	}
	return true;
}

inline bool convey_valid_timestamp_pattern(const std::string& pattern)
{
	if (pattern.find_first_of("\r\n") != std::string::npos) {
		return false;
	}
	// UCRT calls the invalid parameter handler for unsupported conversions.
	for (size_t i = 0; i < pattern.size(); ++i) {
		if (pattern[i] != '%') continue;
		++i;
		if (i < pattern.size() && pattern[i] == '#') ++i;
		if (i == pattern.size() || !std::strchr("aAbBcCdDeFgGhHIjmMprRStTuUVwWxyYzZ%X", pattern[i])) {
			return false;
		}
	}
	return true;
}

inline std::string convey_elapsed_stamp(uint64_t ms)
{
	uint64_t seconds = ms / 1000;
	char stamp[32];
	std::snprintf(stamp, sizeof stamp, "[+%02llu:%02u:%02u] ",
		static_cast<unsigned long long>(seconds / 3600),
		static_cast<unsigned>((seconds / 60) % 60), static_cast<unsigned>(seconds % 60));
	return stamp;
}

struct convey_stamp_state {
	bool at_line_start = true;
	bool after_cr = false;
};

template <typename Stamp>
void convey_stamp_display(const char* buf, size_t bytes, convey_stamp_state& state, std::string& out, bool enabled, Stamp stamp)
{
	for (size_t i = 0; i < bytes; ++i) {
		char c = buf[i];
		if (state.after_cr) {
			state.after_cr = false;
			if (c == '\n') continue;
		}
		if (state.at_line_start && enabled) stamp(out);
		out.push_back(c);
		state.after_cr = c == '\r' && enabled;
		if (state.after_cr) out.push_back('\n');
		state.at_line_start = c == '\n' || state.after_cr;
	}
}

inline void convey_hexdump(const char* buf, size_t bytes, size_t& offset, std::string& out)
{
	constexpr char hex[] = "0123456789abcdef";
	for (size_t i = 0; i < bytes;) {
		size_t row = bytes - i < 16 ? bytes - i : 16;
		char head[2 * sizeof(size_t) + 3];
		std::snprintf(head, sizeof head, "%08zx  ", offset);
		out += head;
		for (size_t j = 0; j < 16; ++j) {
			if (j < row) {
				unsigned char c = static_cast<unsigned char>(buf[i + j]);
				out.push_back(hex[c >> 4]);
				out.push_back(hex[c & 15]);
				out.push_back(' ');
			} else {
				out += "   ";
			}
			if (j == 7) out.push_back(' ');
		}
		out.push_back('|');
		for (size_t j = 0; j < row; ++j) {
			unsigned char c = static_cast<unsigned char>(buf[i + j]);
			out.push_back(c >= 0x20 && c < 0x7f ? static_cast<char>(c) : '.');
		}
		out += "|\n";
		offset += row;
		i += row;
	}
}

inline bool convey_match_feed(std::string& accum, const std::regex& re, const char* buf, size_t bytes)
{
	accum.append(buf, bytes);
	if (std::regex_search(accum, re)) {
		return true;
	}
	if (accum.size() > 65536) accum.erase(0, accum.size() - 4096);
	return false;
}

inline std::string convey_log_session_record(const char* buf, size_t bytes, bool sent)
{
	std::string out = sent ? "> " : "< ";
	out.append(buf, bytes);
	return out;
}

#endif
