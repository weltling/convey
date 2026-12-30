// Copyright (c) 2019-2027 Anatol Belski
// SPDX-License-Identifier: BSD-2-Clause

#ifndef CONVEY_CLI_H
#define CONVEY_CLI_H

#include <iostream>
#include <utility>
#include <vector>
#include "CLI11.hpp"
#include "console.h"
#include "session.h"

enum convey_setup_status {
	convey_setup_ok,
	convey_setup_exit_ok,
	convey_setup_exit_err
};

struct convey_expect_step {
	std::regex re;
	std::string reply;
};

struct convey_automation_cli {
	std::string send_file, init, pattern;
	std::vector<std::string> expect, reply;
	uint32_t send_delay = 0, exit_timeout = 0, expect_timeout = 0;

	void add_options(CLI::App& app)
	{
		app.add_option("--send-file", send_file, "Stream a file to the target after connecting.")->group("Connection")->type_name("FILE");
		app.add_option("--send-delay", send_delay, "Delay in ms between sent lines when sending a file.")->group("Connection")->capture_default_str()->type_name("MS");
		app.add_option("--send-init", init, "Send this string after each connect, with \\r \\n and \\xHH escapes.")->group("Connection")->type_name("STR");
		app.add_option("--exit-on", pattern, "Exit once this regex appears in the received stream.")->group("Connection")->type_name("REGEX");
		app.add_option("--exit-timeout", exit_timeout, "Exit with an error if --exit-on is not seen in N seconds, 0 waits forever.")->group("Connection")->capture_default_str()->type_name("SEC");
		app.add_option("--expect", expect, "Wait for this regex, then send the matching --reply, repeatable.")->group("Connection")->type_name("REGEX")->allow_extra_args(false);
		app.add_option("--reply", reply, "Reply to send when the matching --expect is seen, escapes allowed.")->group("Connection")->type_name("STR")->allow_extra_args(false);
		app.add_option("--expect-timeout", expect_timeout, "Fail if the --expect sequence is not completed in N seconds.")->group("Connection")->capture_default_str()->type_name("SEC");
	}

	bool decode(std::string& send_init, std::regex& exit_pattern, std::vector<convey_expect_step>& steps) const
	{
		send_init.clear();
		steps.clear();
		if (!convey_unescape(init, send_init)) {
			std::cerr << "convey: invalid --send-init escape in '" << init << "'\n";
			return false;
		}
		if (!pattern.empty()) {
			try {
				exit_pattern.assign(pattern, std::regex::ECMAScript);
			} catch (const std::regex_error&) {
				std::cerr << "convey: invalid --exit-on regex '" << pattern << "'\n";
				return false;
			}
		}
		if (expect.size() != reply.size()) {
			std::cerr << "convey: each --expect needs a matching --reply\n";
			return false;
		}
		for (size_t i = 0; i < expect.size(); ++i) {
			convey_expect_step step;
			try {
				step.re.assign(expect[i], std::regex::ECMAScript);
			} catch (const std::regex_error&) {
				std::cerr << "convey: invalid --expect regex '" << expect[i] << "'\n";
				return false;
			}
			if (!convey_unescape(reply[i], step.reply)) {
				std::cerr << "convey: invalid --reply escape in '" << reply[i] << "'\n";
				return false;
			}
			steps.push_back(std::move(step));
		}
		return true;
	}
};

struct convey_display_cli {
	std::string timestamps, timestamp_mode = "off", escape_key;
	bool hex = false, local_echo = false, raw = false, lf = false, crlf = false;
	const CLI::Option* mode_option = nullptr;

	void add_options(CLI::App& app)
	{
		app.add_flag("--timestamps", timestamps, "Show local timestamps. Use iso8601 or a strftime pattern.")
			->group("General")->option_text("[=FORMAT]");
		mode_option = app.add_option("--timestamp-mode", timestamp_mode, "Timestamp mode: off, local, elapsed.")
			->group("General")->option_text("MODE [off]")->check(CLI::IsMember({"off", "local", "elapsed"}));
		app.add_flag("--hex", hex, "Show the received stream as a hex dump instead of text.")->group("General");
		app.add_flag("--local-echo", local_echo, "Echo typed input locally for targets that do not echo.")->group("General");
		app.add_option("--escape", escape_key, "Escape key for the ctrl-a commands, for example ^A or ctrl-].")->group("General")->type_name("KEY");
		app.add_flag("--raw", raw, "Send input with no newline translation. Excludes --lf, --crlf.")->group("General");
		app.add_flag("--lf", lf, "Translate sent CRLF newlines to LF. Excludes --raw, --crlf.")->group("General");
		app.add_flag("--crlf", crlf, "Translate sent LF newlines to CRLF. Excludes --raw, --lf.")->group("General");
	}

	bool decode(convey_timestamp& mode, bool& iso8601, std::string& pattern, convey_eol& eol, char& escape) const
	{
		bool show_timestamps = !timestamps.empty();
		iso8601 = timestamps == "iso8601";
		pattern.clear();
		// Preserve the boolean values accepted by the old flag.
		if (show_timestamps && !iso8601 && timestamps != "time" && !CLI::detail::lexical_cast(timestamps, show_timestamps)) {
			show_timestamps = true;
			if (!convey_valid_timestamp_pattern(timestamps)) {
				std::cerr << "convey: invalid --timestamps format. Use iso8601 or a single line strftime pattern.\n";
				return false;
			}
			pattern = "[" + timestamps + "] ";
		}
		bool local = timestamp_mode == "local" || (show_timestamps && !mode_option->count());
		mode = timestamp_mode == "elapsed" ? convey_timestamp_elapsed : local ? convey_timestamp_local : convey_timestamp_off;
		if (raw + lf + crlf > 1) {
			std::cerr << "convey: --raw, --lf and --crlf are mutually exclusive\n";
			return false;
		}
		eol = raw ? convey_eol_raw : lf ? convey_eol_lf : crlf ? convey_eol_crlf : convey_eol_auto;
		int key = escape_key.empty() ? 1 : convey_parse_escape(escape_key);
		if (key < 0) {
			std::cerr << "convey: unsupported escape key '" << escape_key << "'\n";
			return false;
		}
		escape = static_cast<char>(key);
		return true;
	}
};

struct convey_cli {
	CLI::App app;
	convey_console_options options;
	std::string target;
	bool help_keys = false;
	const char* version;

	convey_cli(const char* description, const char* build_version) : app(description, "convey"), version(build_version)
	{
		app.get_formatter()->column_width(34);
		app.get_formatter()->long_option_alignment_ratio(6.f / 34.f);
		app.get_formatter()->enable_footer_formatting(false);
		app.add_option("target", target, "")->group("");
	}

	CLI::Option* add_connection_options()
	{
		auto* poll = app.add_option("-p,--poll", options.pipe_poll, "Retry the connection for N seconds on startup.")
			->group("Connection")->capture_default_str()->type_name("SECONDS");
		app.add_flag("--reconnect", options.reconnect, "Try to reconnect after connection loss.")->group("Connection");
		app.add_flag("--wait", options.wait, "Wait for the endpoint to appear at startup, retrying forever.")->group("Connection");
		app.add_option("--max-retries", options.max_retries, "Give up reconnecting after N attempts, 0 means unlimited.")
			->group("Connection")->capture_default_str()->type_name("N");
		return poll;
	}

	void add_receive_log()
	{
		app.add_option("--log-recv", options.log_recv_path, "Log only the received stream to a file.")
			->group("Logging")->type_name("FILE");
	}

	void add_log_append()
	{
		app.add_flag("--log-append", options.log_append, "Append to the log files instead of overwriting them.")->group("Logging");
	}

	void add_read_only()
	{
		app.add_flag("--read-only", options.read_only, "Monitor only and do not send anything to the endpoint.")->group("General");
	}

	void add_help_options()
	{
		app.set_help_flag("-h,--help", "Display this help message and exit.")->group("General");
		app.add_flag("--help-keys", help_keys, "List the runtime session key commands and exit.")->group("General");
		app.set_version_flag("-V,--version", version, "Output version information and exit.")->group("General");
	}

	convey_setup_status parse(int argc, char** argv)
	{
		try {
			app.parse(argc, argv);
		} catch (const CLI::CallForHelp& e) {
			app.exit(e);
			return convey_setup_exit_ok;
		} catch (const CLI::CallForVersion& e) {
			app.exit(e);
			return convey_setup_exit_ok;
		} catch (const CLI::ParseError& e) {
			std::cerr << "convey: " << e.what() << '\n'
				<< "Try 'convey --help' for more information." << std::endl;
			return convey_setup_exit_err;
		}
		return convey_setup_ok;
	}
};

const char* convey_platform_description();
int convey_platform_run(convey_cli& cli, int argc, char** argv);

#endif
