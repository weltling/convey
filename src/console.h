#ifndef CONVEY_CONSOLE_H
#define CONVEY_CONSOLE_H

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <regex>
#include <string>

enum convey_eol { convey_eol_auto, convey_eol_raw, convey_eol_lf, convey_eol_crlf };
enum convey_timestamp { convey_timestamp_off, convey_timestamp_local, convey_timestamp_elapsed };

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

#endif
