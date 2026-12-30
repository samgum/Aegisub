// Copyright (c) 2026, samgum
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
// WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
// ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
// WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
// THE POSSIBILITY OF SUCH DAMAGE.

#include "ass_exporter.h"
#include "async_video_provider.h"
#include "compat.h"
#include "dialogs.h"
#include "format.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "project.h"
#include "utils.h"

#include <libaegisub/exception.h>
#include <libaegisub/fs.h>
#include <libaegisub/json.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/collpane.h>
#include <wx/dialog.h>
#include <wx/dirdlg.h>
#include <wx/filedlg.h>
#include <wx/gauge.h>
#include <wx/msgdlg.h>
#include <wx/radiobut.h>
#include <wx/sizer.h>
#include <wx/slider.h>
#include <wx/spinctrl.h>
#include <wx/statbox.h>
#include <wx/statline.h>
#include <wx/stattext.h>
#include <wx/stdpaths.h>
#include <wx/textctrl.h>
#include <wx/utils.h>

#ifdef _WIN32
#include <wx/msw/wrapwin.h>
#include <shellapi.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;

enum class ContainerType {
	Mp4 = 0,
	Mkv = 1,
	Mov = 2,
	WebM = 3
};

enum class CodecType {
	H264 = 0,
	Hevc = 1,
	Av1 = 2
};

enum class ColorMode {
	Auto = 0,
	Sdr = 1,
	Hdr10 = 2,
	Hlg = 3,
	HdrToSdr = 4
};

enum class AudioMode {
	Copy = 0,
	Aac = 1
};

struct MasteringDisplayInfo {
	bool valid = false;
	double red_x = 0.0, red_y = 0.0;
	double green_x = 0.0, green_y = 0.0;
	double blue_x = 0.0, blue_y = 0.0;
	double white_x = 0.0, white_y = 0.0;
	double min_luminance = 0.0, max_luminance = 0.0;
};

struct AudioTrackInfo {
	std::string codec;
	int channels = 2;
	double bitrate_bps = 0.0;
};

struct MediaProbeInfo {
	bool valid = false;
	int width = 0;
	int height = 0;
	double fps = 0.0;
	double duration_sec = 0.0;
	uint64_t file_size_bytes = 0;
	double video_bitrate_bps = 0.0;
	std::string pix_fmt;
	std::string color_primaries;
	std::string color_transfer;
	std::string color_space;
	bool is_10bit = false;
	ColorMode detected_color = ColorMode::Sdr;
	MasteringDisplayInfo mastering;
	int max_cll = 0;
	int max_fall = 0;
	std::vector<AudioTrackInfo> audio_tracks;
};

struct EncoderInfo {
	std::string name;
	CodecType codec = CodecType::H264;
	std::string provider_label;
	bool hardware = false;
};

struct ProcessResult {
	int exit_code = -1;
	bool cancelled = false;
	std::string stdout_text;
	std::string stderr_text;
	std::string error_message;
};

std::string ToLowerAscii(std::string s) {
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char ch) {
		return static_cast<char>(std::tolower(ch));
	});
	return s;
}

std::string Trim(std::string const& s) {
	size_t start = 0;
	while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
	size_t end = s.size();
	while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
	return s.substr(start, end - start);
}

std::string PathToUtf8(fs::path const& p) {
	auto u8 = p.u8string();
	return std::string(reinterpret_cast<const char *>(u8.data()), u8.size());
}

fs::path Utf8ToPath(std::string const& s) {
	return fs::path(reinterpret_cast<const char8_t *>(s.data()),
		reinterpret_cast<const char8_t *>(s.data() + s.size()));
}

wxString AgiPathToWx(agi::fs::path const& p) {
#ifdef _WIN32
	return wxString(p.wstring());
#else
	return to_wx(p.string());
#endif
}

agi::fs::path StdPathToAgi(fs::path const& p) {
#ifdef _WIN32
	return agi::fs::path(p.wstring());
#else
	return agi::fs::path(PathToUtf8(p));
#endif
}

wxString FormatBytes(uint64_t bytes) {
	double val = static_cast<double>(bytes);
	if (val >= 1024.0 * 1024.0 * 1024.0)
		return fmt_wx("%.2f GB", val / (1024.0 * 1024.0 * 1024.0));
	if (val >= 1024.0 * 1024.0)
		return fmt_wx("%.1f MB", val / (1024.0 * 1024.0));
	if (val >= 1024.0)
		return fmt_wx("%.1f KB", val / 1024.0);
	return fmt_wx("%llu B", static_cast<unsigned long long>(bytes));
}

wxString FormatDuration(double seconds) {
	if (seconds < 0.0 || !std::isfinite(seconds)) seconds = 0.0;
	auto total = static_cast<int64_t>(std::llround(seconds));
	int64_t h = total / 3600;
	int64_t m = (total % 3600) / 60;
	int64_t s = total % 60;
	if (h > 0)
		return fmt_wx("%d:%02d:%02d", static_cast<int>(h), static_cast<int>(m), static_cast<int>(s));
	return fmt_wx("%02d:%02d", static_cast<int>(m), static_cast<int>(s));
}

std::string ContainerExtension(ContainerType c) {
	switch (c) {
		case ContainerType::Mkv: return ".mkv";
		case ContainerType::Mov: return ".mov";
		case ContainerType::WebM: return ".webm";
		case ContainerType::Mp4:
		default: return ".mp4";
	}
}

bool AudioCodecCopySupported(ContainerType container, std::string const& codec) {
	if (container == ContainerType::Mkv) return true;
	std::string c = ToLowerAscii(codec);
	if (container == ContainerType::WebM)
		return c == "opus" || c == "vorbis";
	if (c == "aac" || c == "mp3" || c == "ac3" || c == "eac3" || c == "alac" || c == "mp2")
		return true;
	if (container == ContainerType::Mov && (c.rfind("pcm_", 0) == 0 || c == "flac"))
		return true;
	return false;
}

bool AllAudioCopySupported(ContainerType container, std::vector<AudioTrackInfo> const& tracks) {
	for (auto const& t : tracks) {
		if (!t.codec.empty() && !AudioCodecCopySupported(container, t.codec))
			return false;
	}
	return true;
}

std::string AacBitrateForTracks(std::vector<AudioTrackInfo> const& tracks) {
	int max_ch = 2;
	for (auto const& t : tracks) {
		if (t.channels > max_ch) max_ch = t.channels;
	}
	max_ch = std::clamp(max_ch, 1, 16);
	if (max_ch <= 2) return "320k";
	int kbps = std::max(320, std::min(max_ch, 8) * 64);
	return std::to_string(kbps) + "k";
}

/// Escape a path for use inside single quotes in an FFmpeg filtergraph option
/// (e.g. `ass=filename='...'`). Matches FFmpeg's two-level filtergraph + option parser.
std::string EscapeFFmpegFilterPath(fs::path const& path) {
	std::string raw = PathToUtf8(path);
	std::string clean;
	clean.reserve(raw.size());
	for (char ch : raw) {
		if (ch != '\r' && ch != '\n' && ch != '\0')
			clean.push_back(ch);
	}
#ifdef _WIN32
	bool verbatim = clean.rfind("\\\\?\\", 0) == 0 || clean.rfind("//?/", 0) == 0;
	if (!verbatim) {
		for (char &ch : clean) {
			if (ch == '\\') ch = '/';
		}
	}
#endif
	std::string out;
	out.reserve(clean.size() + 16);
	for (char ch : clean) {
		switch (ch) {
			case '\\':
				out += "\\\\";
				break;
			case ':':
			case ',':
			case ';':
			case '[':
			case ']':
				out.push_back('\\');
				out.push_back(ch);
				break;
			case '\'':
				out += "\\'\\''";
				break;
			default:
				out.push_back(ch);
				break;
		}
	}
	return out;
}

bool PathsReferToSameFile(fs::path const& a, fs::path const& b) {
	if (a.empty() || b.empty()) return false;
	std::error_code ec;
	if (fs::exists(a, ec) && fs::exists(b, ec)) {
		if (fs::equivalent(a, b, ec) && !ec) return true;
	}
	auto na = fs::weakly_canonical(a, ec);
	auto nb = fs::weakly_canonical(b, ec);
	if (ec) return a == b;
#ifdef _WIN32
	return ToLowerAscii(PathToUtf8(na)) == ToLowerAscii(PathToUtf8(nb));
#else
	return na == nb;
#endif
}

fs::path FindExecutable(std::string const& configured_path, std::string const& base_name) {
	std::error_code ec;
	if (!configured_path.empty()) {
		fs::path p = Utf8ToPath(configured_path);
		if (fs::is_regular_file(p, ec)) return p;
	}

#ifdef _WIN32
	std::string exe_name = base_name + ".exe";
#else
	std::string exe_name = base_name;
#endif

	// 1. Alongside Aegisub executable
	fs::path app_exe = Utf8ToPath(from_wx(wxStandardPaths::Get().GetExecutablePath()));
	if (!app_exe.empty()) {
		fs::path sibling = app_exe.parent_path() / exe_name;
		if (fs::is_regular_file(sibling, ec)) return sibling;
		fs::path sub = app_exe.parent_path() / "bin" / exe_name;
		if (fs::is_regular_file(sub, ec)) return sub;
	}

	// 2. Search PATH
	wxString path_env;
	if (wxGetEnv("PATH", &path_env)) {
		std::string path_str = from_wx(path_env);
#ifdef _WIN32
		const char sep = ';';
#else
		const char sep = ':';
#endif
		std::istringstream iss(path_str);
		std::string dir;
		while (std::getline(iss, dir, sep)) {
			if (dir.empty()) continue;
			fs::path cand = Utf8ToPath(dir) / exe_name;
			if (fs::is_regular_file(cand, ec)) return cand;
		}
	}

#ifndef _WIN32
	// 3. Common macOS / Linux locations when GUI apps have a minimal PATH
	for (const char *dir : {"/opt/homebrew/bin", "/usr/local/bin", "/usr/bin", "/bin"}) {
		fs::path cand = fs::path(dir) / exe_name;
		if (fs::is_regular_file(cand, ec)) return cand;
	}
#endif

	return {};
}

fs::path DeriveFFprobePath(fs::path const& ffmpeg_path) {
	std::error_code ec;
#ifdef _WIN32
	const std::string probe_name = "ffprobe.exe";
#else
	const std::string probe_name = "ffprobe";
#endif
	if (!ffmpeg_path.empty()) {
		fs::path sibling = ffmpeg_path.parent_path() / probe_name;
		if (fs::is_regular_file(sibling, ec)) return sibling;
	}
	return FindExecutable("", "ffprobe");
}

#ifdef _WIN32
std::wstring Utf8ToWide(std::string const& s) {
	if (s.empty()) return {};
	int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
	if (len <= 0) return {};
	std::wstring w(static_cast<size_t>(len), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), len);
	return w;
}

std::wstring QuoteWindowsArg(std::wstring const& arg) {
	if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos)
		return arg;
	std::wstring out = L"\"";
	size_t backslashes = 0;
	for (wchar_t ch : arg) {
		if (ch == L'\\') {
			++backslashes;
		} else if (ch == L'"') {
			out.append(backslashes * 2 + 1, L'\\');
			out.push_back(L'"');
			backslashes = 0;
		} else {
			out.append(backslashes, L'\\');
			backslashes = 0;
			out.push_back(ch);
		}
	}
	out.append(backslashes * 2, L'\\');
	out.push_back(L'"');
	return out;
}
#endif

ProcessResult RunExternalProcess(
	fs::path const& exe,
	std::vector<std::string> const& args,
	std::atomic<bool> *cancel_flag,
	std::function<void(std::string const&)> on_stdout_line = nullptr,
	std::function<void(std::string const&)> on_stderr_line = nullptr
) {
	ProcessResult res;
	if (exe.empty()) {
		res.error_message = "Executable not found.";
		return res;
	}

#ifdef _WIN32
	SECURITY_ATTRIBUTES sa{};
	sa.nLength = sizeof(sa);
	sa.bInheritHandle = TRUE;

	HANDLE out_read = nullptr, out_write = nullptr;
	HANDLE err_read = nullptr, err_write = nullptr;
	if (!CreatePipe(&out_read, &out_write, &sa, 0) || !CreatePipe(&err_read, &err_write, &sa, 0)) {
		if (out_read) CloseHandle(out_read);
		if (out_write) CloseHandle(out_write);
		if (err_read) CloseHandle(err_read);
		if (err_write) CloseHandle(err_write);
		res.error_message = "Failed to create process pipes.";
		return res;
	}
	SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);

	std::wstring cmdline = QuoteWindowsArg(exe.wstring());
	for (auto const& a : args) {
		cmdline.push_back(L' ');
		cmdline += QuoteWindowsArg(Utf8ToWide(a));
	}

	STARTUPINFOW si{};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdOutput = out_write;
	si.hStdError = err_write;
	si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

	PROCESS_INFORMATION pi{};
	BOOL ok = CreateProcessW(
		exe.wstring().c_str(),
		cmdline.data(),
		nullptr,
		nullptr,
		TRUE,
		CREATE_NO_WINDOW,
		nullptr,
		nullptr,
		&si,
		&pi
	);

	CloseHandle(out_write);
	CloseHandle(err_write);

	if (!ok) {
		CloseHandle(out_read);
		CloseHandle(err_read);
		res.error_message = "Failed to launch process.";
		return res;
	}

	std::thread err_reader([&]() {
		char buf[4096];
		std::string pending;
		DWORD read_bytes = 0;
		while (ReadFile(err_read, buf, sizeof(buf), &read_bytes, nullptr) && read_bytes > 0) {
			res.stderr_text.append(buf, read_bytes);
			if (on_stderr_line) {
				pending.append(buf, read_bytes);
				size_t pos = 0;
				while ((pos = pending.find_first_of("\r\n")) != std::string::npos) {
					std::string line = pending.substr(0, pos);
					pending.erase(0, pos + 1);
					if (!line.empty()) on_stderr_line(line);
				}
			}
		}
		if (on_stderr_line && !pending.empty()) on_stderr_line(pending);
	});

	std::thread out_reader([&]() {
		char buf[4096];
		std::string pending;
		DWORD read_bytes = 0;
		while (ReadFile(out_read, buf, sizeof(buf), &read_bytes, nullptr) && read_bytes > 0) {
			res.stdout_text.append(buf, read_bytes);
			if (on_stdout_line) {
				pending.append(buf, read_bytes);
				size_t pos = 0;
				while ((pos = pending.find_first_of("\r\n")) != std::string::npos) {
					std::string line = pending.substr(0, pos);
					pending.erase(0, pos + 1);
					if (!line.empty()) on_stdout_line(line);
				}
			}
		}
		if (on_stdout_line && !pending.empty()) on_stdout_line(pending);
	});

	while (true) {
		DWORD wait = WaitForSingleObject(pi.hProcess, 100);
		if (wait == WAIT_OBJECT_0) break;
		if (cancel_flag && cancel_flag->load()) {
			res.cancelled = true;
			TerminateProcess(pi.hProcess, 1);
			WaitForSingleObject(pi.hProcess, 3000);
			break;
		}
	}

	DWORD exit_code = 1;
	GetExitCodeProcess(pi.hProcess, &exit_code);
	res.exit_code = static_cast<int>(exit_code);

	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	out_reader.join();
	err_reader.join();
	CloseHandle(out_read);
	CloseHandle(err_read);
	return res;
#else
	int out_pipe[2] = {-1, -1};
	int err_pipe[2] = {-1, -1};
	if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
		if (out_pipe[0] >= 0) close(out_pipe[0]);
		if (out_pipe[1] >= 0) close(out_pipe[1]);
		if (err_pipe[0] >= 0) close(err_pipe[0]);
		if (err_pipe[1] >= 0) close(err_pipe[1]);
		res.error_message = "Failed to create pipes.";
		return res;
	}

	std::string exe_utf8 = PathToUtf8(exe);
	std::vector<char *> argv;
	argv.reserve(args.size() + 2);
	argv.push_back(const_cast<char *>(exe_utf8.c_str()));
	for (auto const& a : args) argv.push_back(const_cast<char *>(a.c_str()));
	argv.push_back(nullptr);

	pid_t pid = fork();
	if (pid < 0) {
		close(out_pipe[0]); close(out_pipe[1]);
		close(err_pipe[0]); close(err_pipe[1]);
		res.error_message = "Failed to fork process.";
		return res;
	}
	if (pid == 0) {
		dup2(out_pipe[1], STDOUT_FILENO);
		dup2(err_pipe[1], STDERR_FILENO);
		close(out_pipe[0]); close(out_pipe[1]);
		close(err_pipe[0]); close(err_pipe[1]);
		execv(exe_utf8.c_str(), argv.data());
		_exit(127);
	}

	close(out_pipe[1]);
	close(err_pipe[1]);

	fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
	fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);

	bool out_open = true;
	bool err_open = true;
	std::string out_pending, err_pending;
	char buf[4096];

	auto flush_lines = [](std::string &pending, std::function<void(std::string const&)> const& cb) {
		if (!cb) return;
		size_t pos = 0;
		while ((pos = pending.find_first_of("\r\n")) != std::string::npos) {
			std::string line = pending.substr(0, pos);
			pending.erase(0, pos + 1);
			if (!line.empty()) cb(line);
		}
	};

	while (out_open || err_open) {
		if (cancel_flag && cancel_flag->load() && !res.cancelled) {
			res.cancelled = true;
			kill(pid, SIGTERM);
		}
		struct pollfd fds[2];
		nfds_t nfds = 0;
		int out_idx = -1, err_idx = -1;
		if (out_open) { out_idx = static_cast<int>(nfds); fds[nfds++] = {out_pipe[0], POLLIN, 0}; }
		if (err_open) { err_idx = static_cast<int>(nfds); fds[nfds++] = {err_pipe[0], POLLIN, 0}; }
		int pr = poll(fds, nfds, 100);
		if (pr > 0) {
			if (out_idx >= 0 && (fds[out_idx].revents & (POLLIN | POLLHUP))) {
				ssize_t n = read(out_pipe[0], buf, sizeof(buf));
				if (n > 0) {
					res.stdout_text.append(buf, static_cast<size_t>(n));
					if (on_stdout_line) {
						out_pending.append(buf, static_cast<size_t>(n));
						flush_lines(out_pending, on_stdout_line);
					}
				} else if (n == 0) {
					out_open = false;
				}
			}
			if (err_idx >= 0 && (fds[err_idx].revents & (POLLIN | POLLHUP))) {
				ssize_t n = read(err_pipe[0], buf, sizeof(buf));
				if (n > 0) {
					res.stderr_text.append(buf, static_cast<size_t>(n));
					if (on_stderr_line) {
						err_pending.append(buf, static_cast<size_t>(n));
						flush_lines(err_pending, on_stderr_line);
					}
				} else if (n == 0) {
					err_open = false;
				}
			}
		}
	}

	if (on_stdout_line && !out_pending.empty()) on_stdout_line(out_pending);
	if (on_stderr_line && !err_pending.empty()) on_stderr_line(err_pending);

	close(out_pipe[0]);
	close(err_pipe[0]);

	int status = 0;
	waitpid(pid, &status, 0);
	if (WIFEXITED(status)) res.exit_code = WEXITSTATUS(status);
	else res.exit_code = 1;
	return res;
#endif
}

void RevealFileInManager(fs::path const& file_path) {
	if (file_path.empty()) return;
#ifdef _WIN32
	std::wstring param = L"/select,\"" + file_path.wstring() + L"\"";
	ShellExecuteW(nullptr, L"open", L"explorer.exe", param.c_str(), nullptr, SW_SHOWNORMAL);
#elif defined(__APPLE__)
	std::vector<std::string> args = {"-R", PathToUtf8(file_path)};
	RunExternalProcess("/usr/bin/open", args, nullptr);
#else
	std::vector<std::string> args = {PathToUtf8(file_path.parent_path())};
	RunExternalProcess("/usr/bin/xdg-open", args, nullptr);
#endif
}

double ParseRational(std::string const& s) {
	auto slash = s.find('/');
	if (slash == std::string::npos) {
		try { return std::stod(s); } catch (...) { return 0.0; }
	}
	try {
		double num = std::stod(s.substr(0, slash));
		double den = std::stod(s.substr(slash + 1));
		return den > 0.0 ? num / den : 0.0;
	} catch (...) {
		return 0.0;
	}
}

std::string JsonString(json::Object const& obj, std::string const& key) {
	auto it = obj.find(key);
	if (it == obj.end()) return {};
	try { return static_cast<json::String const&>(it->second); } catch (...) {}
	return {};
}

double JsonNumberOrString(json::Object const& obj, std::string const& key) {
	auto it = obj.find(key);
	if (it == obj.end()) return 0.0;
	try { return static_cast<double>(static_cast<json::Integer const&>(it->second)); } catch (...) {}
	try { return static_cast<double>(static_cast<json::Double const&>(it->second)); } catch (...) {}
	try {
		std::string s = static_cast<json::String const&>(it->second);
		return std::stod(s);
	} catch (...) {}
	return 0.0;
}

MediaProbeInfo ProbeMediaFile(fs::path const& ffprobe_path, fs::path const& video_path, std::atomic<bool> *cancel_flag) {
	MediaProbeInfo info;
	std::error_code ec;
	if (fs::is_regular_file(video_path, ec))
		info.file_size_bytes = fs::file_size(video_path, ec);

	if (ffprobe_path.empty() || video_path.empty()) return info;

	std::vector<std::string> args = {
		"-v", "quiet",
		"-print_format", "json",
		"-show_format",
		"-show_streams",
		PathToUtf8(video_path)
	};
	auto res = RunExternalProcess(ffprobe_path, args, cancel_flag);
	if (res.exit_code != 0 || res.stdout_text.empty()) return info;

	try {
		std::istringstream iss(res.stdout_text);
		auto parsed = agi::json_util::parse(iss);
		auto const& root = static_cast<json::Object const&>(parsed);

		if (auto fit = root.find("format"); fit != root.end()) {
			auto const& fmt = static_cast<json::Object const&>(fit->second);
			info.duration_sec = JsonNumberOrString(fmt, "duration");
			double sz = JsonNumberOrString(fmt, "size");
			if (sz > 0.0) info.file_size_bytes = static_cast<uint64_t>(sz);
			double fmt_br = JsonNumberOrString(fmt, "bit_rate");
			if (info.video_bitrate_bps <= 0.0 && fmt_br > 0.0)
				info.video_bitrate_bps = fmt_br;
		}

		bool found_video = false;
		if (auto sit = root.find("streams"); sit != root.end()) {
			auto const& streams = static_cast<json::Array const&>(sit->second);
			for (auto const& elem : streams) {
				auto const& st = static_cast<json::Object const&>(elem);
				std::string ctype = JsonString(st, "codec_type");
				if (ctype == "video" && !found_video) {
					bool is_pic = false;
					if (auto dit = st.find("disposition"); dit != st.end()) {
						auto const& disp = static_cast<json::Object const&>(dit->second);
						if (JsonNumberOrString(disp, "attached_pic") >= 1.0) is_pic = true;
					}
					if (is_pic) continue;

					found_video = true;
					info.width = static_cast<int>(JsonNumberOrString(st, "width"));
					info.height = static_cast<int>(JsonNumberOrString(st, "height"));
					double fps = ParseRational(JsonString(st, "avg_frame_rate"));
					if (fps <= 0.0 || fps > 240.0)
						fps = ParseRational(JsonString(st, "r_frame_rate"));
					info.fps = fps > 0.0 ? fps : 24.0;
					double st_dur = JsonNumberOrString(st, "duration");
					if (info.duration_sec <= 0.0 && st_dur > 0.0)
						info.duration_sec = st_dur;
					double st_br = JsonNumberOrString(st, "bit_rate");
					if (st_br > 0.0) info.video_bitrate_bps = st_br;

					info.pix_fmt = ToLowerAscii(JsonString(st, "pix_fmt"));
					info.color_primaries = ToLowerAscii(JsonString(st, "color_primaries"));
					info.color_transfer = ToLowerAscii(JsonString(st, "color_transfer"));
					info.color_space = ToLowerAscii(JsonString(st, "color_space"));

					info.is_10bit = info.pix_fmt.find("10le") != std::string::npos
						|| info.pix_fmt.find("10be") != std::string::npos
						|| info.pix_fmt.find("p010") != std::string::npos
						|| info.pix_fmt.find("12le") != std::string::npos;

					if (info.color_transfer == "smpte2084")
						info.detected_color = ColorMode::Hdr10;
					else if (info.color_transfer == "arib-std-b67")
						info.detected_color = ColorMode::Hlg;
					else
						info.detected_color = ColorMode::Sdr;
				} else if (ctype == "audio") {
					AudioTrackInfo track;
					track.codec = ToLowerAscii(JsonString(st, "codec_name"));
					int ch = static_cast<int>(JsonNumberOrString(st, "channels"));
					track.channels = ch > 0 ? ch : 2;
					track.bitrate_bps = JsonNumberOrString(st, "bit_rate");
					info.audio_tracks.push_back(track);
				}
			}
		}

		info.valid = found_video && info.width > 0 && info.height > 0;

		// Probe HDR10 static mastering display / MaxCLL metadata from first frame when HDR10 is detected
		if (info.valid && info.detected_color == ColorMode::Hdr10 && (!cancel_flag || !cancel_flag->load())) {
			std::vector<std::string> hdr_args = {
				"-v", "quiet",
				"-print_format", "json",
				"-select_streams", "v:0",
				"-read_intervals", "%+#1",
				"-show_frames",
				"-show_entries", "frame=side_data_list",
				PathToUtf8(video_path)
			};
			auto hres = RunExternalProcess(ffprobe_path, hdr_args, cancel_flag);
			if (hres.exit_code == 0 && !hres.stdout_text.empty()) {
				try {
					std::istringstream hiss(hres.stdout_text);
					auto hparsed = agi::json_util::parse(hiss);
					auto const& hroot = static_cast<json::Object const&>(hparsed);
					if (auto fit = hroot.find("frames"); fit != hroot.end()) {
						auto const& frames = static_cast<json::Array const&>(fit->second);
						for (auto const& fe : frames) {
							auto const& fobj = static_cast<json::Object const&>(fe);
							if (auto sdit = fobj.find("side_data_list"); sdit != fobj.end()) {
								auto const& sdlist = static_cast<json::Array const&>(sdit->second);
								for (auto const& sde : sdlist) {
									auto const& sd = static_cast<json::Object const&>(sde);
									std::string sdtype = ToLowerAscii(JsonString(sd, "side_data_type"));
									if (sdtype.find("mastering display") != std::string::npos) {
										double rx = ParseRational(JsonString(sd, "red_x"));
										double ry = ParseRational(JsonString(sd, "red_y"));
										double gx = ParseRational(JsonString(sd, "green_x"));
										double gy = ParseRational(JsonString(sd, "green_y"));
										double bx = ParseRational(JsonString(sd, "blue_x"));
										double by = ParseRational(JsonString(sd, "blue_y"));
										double wx = ParseRational(JsonString(sd, "white_point_x"));
										double wy = ParseRational(JsonString(sd, "white_point_y"));
										double minl = ParseRational(JsonString(sd, "min_luminance"));
										double maxl = ParseRational(JsonString(sd, "max_luminance"));
										if (rx > 0 && ry > 0 && gx > 0 && gy > 0 && bx > 0 && by > 0 && wx > 0 && wy > 0 && maxl > 0) {
											info.mastering = {true, rx, ry, gx, gy, bx, by, wx, wy, minl, maxl};
										}
									} else if (sdtype.find("content light level") != std::string::npos) {
										info.max_cll = static_cast<int>(JsonNumberOrString(sd, "max_content"));
										info.max_fall = static_cast<int>(JsonNumberOrString(sd, "max_average"));
									}
								}
							}
						}
					}
				} catch (...) {}
			}
		}
	} catch (...) {
		info.valid = false;
	}
	return info;
}

std::string FormatMasteringDisplayX265(MasteringDisplayInfo const& m) {
	auto c = [](double v) -> unsigned long long { return static_cast<unsigned long long>(std::llround(std::max(0.0, v * 50000.0))); };
	auto l = [](double v) -> unsigned long long { return static_cast<unsigned long long>(std::llround(std::max(0.0, v * 10000.0))); };
	std::ostringstream oss;
	oss << "G(" << c(m.green_x) << "," << c(m.green_y) << ")"
	    << "B(" << c(m.blue_x) << "," << c(m.blue_y) << ")"
	    << "R(" << c(m.red_x) << "," << c(m.red_y) << ")"
	    << "WP(" << c(m.white_x) << "," << c(m.white_y) << ")"
	    << "L(" << l(m.max_luminance) << "," << l(m.min_luminance) << ")";
	return oss.str();
}

std::vector<EncoderInfo> ProbeAvailableEncoders(fs::path const& ffmpeg_path, std::atomic<bool> *cancel_flag) {
	std::vector<EncoderInfo> result;
	if (ffmpeg_path.empty()) return result;

	auto res = RunExternalProcess(ffmpeg_path, {"-hide_banner", "-encoders"}, cancel_flag);
	if (res.exit_code != 0) return result;

	std::string const& listing = res.stdout_text;
	auto has_encoder = [&](std::string const& name) {
		std::istringstream iss(listing);
		std::string line;
		while (std::getline(iss, line)) {
			std::istringstream ls(line);
			std::string flags, enc;
			if ((ls >> flags >> enc) && enc == name) return true;
		}
		return false;
	};

	const std::vector<EncoderInfo> candidates = {
		{"h264_nvenc",        CodecType::H264, "NVIDIA NVENC",       true},
		{"h264_videotoolbox", CodecType::H264, "Apple VideoToolbox", true},
		{"h264_qsv",          CodecType::H264, "Intel QSV",          true},
		{"h264_amf",          CodecType::H264, "AMD AMF",            true},
		{"libx264",           CodecType::H264, "CPU",                false},
		{"hevc_nvenc",        CodecType::Hevc, "NVIDIA NVENC",       true},
		{"hevc_videotoolbox", CodecType::Hevc, "Apple VideoToolbox", true},
		{"hevc_qsv",          CodecType::Hevc, "Intel QSV",          true},
		{"hevc_amf",          CodecType::Hevc, "AMD AMF",            true},
		{"libx265",           CodecType::Hevc, "CPU",                false},
		{"av1_nvenc",         CodecType::Av1,  "NVIDIA NVENC",       true},
		{"av1_videotoolbox",  CodecType::Av1,  "Apple VideoToolbox", true},
		{"av1_qsv",           CodecType::Av1,  "Intel QSV",          true},
		{"av1_amf",           CodecType::Av1,  "AMD AMF",            true},
		{"libsvtav1",         CodecType::Av1,  "CPU",                false},
		{"libaom-av1",        CodecType::Av1,  "CPU",                false},
	};

	for (auto const& c : candidates) {
		if (has_encoder(c.name))
			result.push_back(c);
	}
	return result;
}

std::string NvencPresetFromIndex(int idx) {
	switch (idx) {
		case 0: return "p2";
		case 1: return "p4";
		case 2: return "p5";
		default: return "p7";
	}
}

std::string SoftwarePresetFromIndex(int idx) {
	switch (idx) {
		case 0: return "superfast";
		case 1: return "medium";
		case 2: return "slow";
		default: return "veryslow";
	}
}

std::string QsvPresetFromIndex(int idx) {
	switch (idx) {
		case 0: return "faster";
		case 1: return "medium";
		case 2: return "slow";
		default: return "veryslow";
	}
}

std::string AmfQualityFromIndex(int idx) {
	switch (idx) {
		case 0: return "speed";
		case 1: return "balanced";
		default: return "quality";
	}
}

class DialogExportVideo final : public wxDialog {
	agi::Context *c;
	MediaProbeInfo probe_info;
	std::vector<EncoderInfo> available_encoders;
	fs::path ffmpeg_path;
	fs::path ffprobe_path;
	fs::path last_completed_output;

	// UI Controls
	wxTextCtrl *video_path_ctrl = nullptr;
	wxButton *browse_video_btn = nullptr;
	wxStaticText *probe_summary_label = nullptr;

	wxRadioButton *sub_current_radio = nullptr;
	wxRadioButton *sub_external_radio = nullptr;
	wxTextCtrl *sub_path_ctrl = nullptr;
	wxButton *browse_sub_btn = nullptr;

	wxCheckBox *same_dir_cb = nullptr;
	wxTextCtrl *output_dir_ctrl = nullptr;
	wxButton *browse_dir_btn = nullptr;
	wxTextCtrl *output_name_ctrl = nullptr;
	wxChoice *container_choice = nullptr;

	wxChoice *color_mode_choice = nullptr;
	wxChoice *codec_choice = nullptr;
	wxChoice *encoder_choice = nullptr;
	wxChoice *preset_choice = nullptr;
	wxSlider *quality_slider = nullptr;
	wxSpinCtrl *quality_spin = nullptr;
	wxChoice *audio_mode_choice = nullptr;

	wxCheckBox *preserve_soft_subs_cb = nullptr;
	wxCheckBox *preserve_attachments_cb = nullptr;
	wxCheckBox *strip_metadata_cb = nullptr;

	wxTextCtrl *fonts_dir_ctrl = nullptr;
	wxButton *browse_fonts_btn = nullptr;
	wxTextCtrl *ffmpeg_path_ctrl = nullptr;
	wxButton *browse_ffmpeg_btn = nullptr;
	wxStaticText *ffmpeg_status_label = nullptr;

	wxStaticText *size_estimate_label = nullptr;
	wxButton *sample_estimate_btn = nullptr;
	wxStaticText *audio_note_label = nullptr;
	wxGauge *progress_gauge = nullptr;
	wxStaticText *status_label = nullptr;
	wxTextCtrl *log_ctrl = nullptr;

	wxButton *start_btn = nullptr;
	wxButton *cancel_btn = nullptr;
	wxButton *open_folder_btn = nullptr;
	wxButton *close_btn = nullptr;

	std::thread worker_thread;
	std::thread probe_thread;
	std::atomic<bool> cancel_export{false};
	std::atomic<bool> cancel_probe{false};
	std::atomic<bool> encoding{false};
	std::atomic<bool> destroyed{false};

	std::vector<std::string> encoder_choice_values;
	std::string preferred_encoder_name;
	bool updating_controls = false;

	ColorMode EffectiveColorMode() const {
		int sel = color_mode_choice ? color_mode_choice->GetSelection() : 0;
		if (sel == 1) return ColorMode::Sdr;
		if (sel == 2) return ColorMode::Hdr10;
		if (sel == 3) return ColorMode::Hlg;
		if (sel == 4) return ColorMode::HdrToSdr;
		return probe_info.valid ? probe_info.detected_color : ColorMode::Sdr;
	}

	bool OutputIs10Bit() const {
		ColorMode mode = EffectiveColorMode();
		if (mode == ColorMode::HdrToSdr) return false;
		if (mode == ColorMode::Hdr10 || mode == ColorMode::Hlg) return true;
		CodecType codec = EffectiveCodec();
		return (codec == CodecType::Hevc || codec == CodecType::Av1) && probe_info.valid && probe_info.is_10bit;
	}

	CodecType EffectiveCodec() const {
		if (SelectedContainer() == ContainerType::WebM)
			return CodecType::Av1;
		ColorMode mode = EffectiveColorMode();
		int sel = codec_choice ? codec_choice->GetSelection() : 0;
		if (mode == ColorMode::Hdr10 || mode == ColorMode::Hlg)
			return sel == 2 ? CodecType::Av1 : CodecType::Hevc;
		if (sel == 1) return CodecType::Hevc;
		if (sel == 2) return CodecType::Av1;
		return CodecType::H264;
	}

	ContainerType SelectedContainer() const {
		int sel = container_choice ? container_choice->GetSelection() : 0;
		if (sel == 1) return ContainerType::Mkv;
		if (sel == 2) return ContainerType::Mov;
		if (sel == 3) return ContainerType::WebM;
		return ContainerType::Mp4;
	}

	std::string ResolvedEncoderName() const {
		int sel = encoder_choice ? encoder_choice->GetSelection() : 0;
		if (sel > 0 && static_cast<size_t>(sel) < encoder_choice_values.size())
			return encoder_choice_values[sel];

		CodecType codec = EffectiveCodec();
		for (auto const& e : available_encoders) {
			if (e.codec == codec) return e.name;
		}
		if (codec == CodecType::Av1) return "libsvtav1";
		return codec == CodecType::Hevc ? "libx265" : "libx264";
	}

	fs::path ResolvedOutputDir() const {
		fs::path video_p = Utf8ToPath(from_wx(video_path_ctrl->GetValue()));
		if (same_dir_cb->GetValue() || output_dir_ctrl->GetValue().IsEmpty()) {
			if (!video_p.empty()) return video_p.parent_path();
		}
		return Utf8ToPath(from_wx(output_dir_ctrl->GetValue()));
	}

	fs::path ResolvedOutputPath() const {
		fs::path dir = ResolvedOutputDir();
		std::string name = Trim(from_wx(output_name_ctrl->GetValue()));
		if (name.empty()) name = "output_hardsub";
		fs::path file = Utf8ToPath(name);
		std::string ext = ContainerExtension(SelectedContainer());
		if (ToLowerAscii(PathToUtf8(file.extension())) != ext)
			file.replace_extension(ext);
		return dir.empty() ? file : (dir / file);
	}

	void SavePreferences() {
		OPT_SET("Tool/Export Video/FFmpeg Path")->SetString(from_wx(ffmpeg_path_ctrl->GetValue()));
		OPT_SET("Tool/Export Video/Fonts Dir")->SetString(from_wx(fonts_dir_ctrl->GetValue()));
		OPT_SET("Tool/Export Video/Same As Source Dir")->SetBool(same_dir_cb->GetValue());
		OPT_SET("Tool/Export Video/Output Dir")->SetString(from_wx(output_dir_ctrl->GetValue()));
		OPT_SET("Tool/Export Video/Container")->SetInt(container_choice->GetSelection());
		OPT_SET("Tool/Export Video/Color Mode")->SetInt(color_mode_choice->GetSelection());
		OPT_SET("Tool/Export Video/Codec")->SetInt(codec_choice->GetSelection());
		int enc_sel = encoder_choice->GetSelection();
		std::string enc_val = (enc_sel >= 0 && static_cast<size_t>(enc_sel) < encoder_choice_values.size())
			? encoder_choice_values[enc_sel] : "auto";
		OPT_SET("Tool/Export Video/Encoder")->SetString(enc_val);
		OPT_SET("Tool/Export Video/Preset")->SetInt(preset_choice->GetSelection());
		OPT_SET("Tool/Export Video/Quality")->SetInt(quality_spin->GetValue());
		OPT_SET("Tool/Export Video/Audio Mode")->SetInt(audio_mode_choice->GetSelection());
		OPT_SET("Tool/Export Video/Preserve Soft Subtitles")->SetBool(preserve_soft_subs_cb->GetValue());
		OPT_SET("Tool/Export Video/Preserve Attachments")->SetBool(preserve_attachments_cb->GetValue());
		OPT_SET("Tool/Export Video/Strip Metadata")->SetBool(strip_metadata_cb->GetValue());
	}

	void SuggestOutputFilename() {
		fs::path video_p = Utf8ToPath(from_wx(video_path_ctrl->GetValue()));
		if (video_p.empty()) return;
		std::string stem = PathToUtf8(video_p.stem());
		if (stem.empty()) stem = "video";
		std::string suggested = stem + "_hardsub" + ContainerExtension(SelectedContainer());
		output_name_ctrl->SetValue(to_wx(suggested));
	}

	void SyncOutputExtension() {
		std::string name = Trim(from_wx(output_name_ctrl->GetValue()));
		if (name.empty()) return;
		fs::path p = Utf8ToPath(name);
		p.replace_extension(ContainerExtension(SelectedContainer()));
		output_name_ctrl->ChangeValue(to_wx(PathToUtf8(p)));
	}

	void RefreshEncoderDropdown() {
		updating_controls = true;
		CodecType codec = EffectiveCodec();

		if (SelectedContainer() == ContainerType::WebM) {
			codec_choice->SetSelection(2);
			codec_choice->Enable(false);
		} else if (EffectiveColorMode() == ColorMode::Hdr10 || EffectiveColorMode() == ColorMode::Hlg) {
			if (codec_choice->GetSelection() == 0)
				codec_choice->SetSelection(1);
			codec_choice->Enable(!encoding.load());
		} else {
			codec_choice->Enable(!encoding.load());
		}

		std::string current_val = preferred_encoder_name;
		int cur_sel = encoder_choice->GetSelection();
		if (cur_sel >= 0 && static_cast<size_t>(cur_sel) < encoder_choice_values.size())
			current_val = encoder_choice_values[cur_sel];

		encoder_choice->Clear();
		encoder_choice_values.clear();

		std::vector<EncoderInfo> matching;
		for (auto const& e : available_encoders) {
			if (e.codec == codec) matching.push_back(e);
		}

		wxString auto_label = _("Auto");
		if (!matching.empty()) {
			auto const& best = matching.front();
			auto_label = fmt_tl("Auto (%s | %s)", to_wx(best.provider_label), to_wx(best.name));
		}
		encoder_choice->Append(auto_label);
		encoder_choice_values.push_back("auto");

		int target_sel = 0;
		for (auto const& e : matching) {
			wxString label = e.hardware
				? fmt_wx("%s (GPU) | %s", to_wx(e.provider_label), to_wx(e.name))
				: fmt_wx("%s | %s", to_wx(e.provider_label), to_wx(e.name));
			encoder_choice->Append(label);
			encoder_choice_values.push_back(e.name);
			if (e.name == current_val)
				target_sel = static_cast<int>(encoder_choice_values.size()) - 1;
		}
		encoder_choice->SetSelection(target_sel);
		encoder_choice->SetToolTip(encoder_choice->GetStringSelection());
		updating_controls = false;
	}

	void UpdateContainerDependentOptions() {
		bool is_mkv = SelectedContainer() == ContainerType::Mkv;
		bool busy = encoding.load();
		preserve_soft_subs_cb->Enable(!busy && is_mkv);
		preserve_attachments_cb->Enable(!busy && is_mkv && !strip_metadata_cb->GetValue());
		if (!is_mkv) {
			preserve_soft_subs_cb->SetValue(false);
			preserve_attachments_cb->SetValue(false);
		}
	}

	void UpdateSizeEstimate() {
		double duration = probe_info.duration_sec;
		int width = probe_info.width;
		int height = probe_info.height;
		double fps = probe_info.fps;
		uint64_t src_bytes = probe_info.file_size_bytes;

		if (duration <= 0.0 && c->project->VideoProvider()) {
			auto *vp = c->project->VideoProvider();
			if (vp->GetFrameCount() > 0 && vp->GetFPS().FPS() > 0.0) {
				duration = static_cast<double>(vp->GetFrameCount()) / vp->GetFPS().FPS();
				width = vp->GetWidth();
				height = vp->GetHeight();
				fps = vp->GetFPS().FPS();
			}
		}

		if (duration <= 0.0 || width <= 0 || height <= 0) {
			wxString txt = _("Estimated output size: - (waiting for video info)");
			size_estimate_label->SetLabel(txt);
			size_estimate_label->SetToolTip(txt);
			if (audio_note_label) {
				audio_note_label->SetLabel(wxEmptyString);
				audio_note_label->SetToolTip(wxEmptyString);
				audio_note_label->Hide();
			}
			return;
		}

		// Empirical bitrate model anchored at 1080p @ 30fps, libx264 CRF 18 (~6-9 Mbps)
		double pixels_ratio = (static_cast<double>(width) * static_cast<double>(height)) / (1920.0 * 1080.0);
		double fps_ratio = std::clamp(fps / 30.0, 0.5, 2.5);
		double resolution_scale = std::pow(pixels_ratio, 0.95) * std::pow(fps_ratio, 0.75);

		CodecType codec = EffectiveCodec();
		std::string enc = ResolvedEncoderName();
		bool is_hw = (enc != "libx264" && enc != "libx265" && enc != "libsvtav1" && enc != "libaom-av1");
		double codec_factor = (codec == CodecType::Av1) ? 0.52 : ((codec == CodecType::Hevc) ? 0.65 : 1.0);
		if (OutputIs10Bit()) codec_factor *= 1.08;
		// Hardware VBR/CQP encoders at the same numeric CQ/QP typically produce 1.8x-2.4x
		// higher bitrate than libx264/libx265 CRF on complex/grainy footage.
		double hw_factor = 1.0;
		if (enc.size() > 6 && enc.compare(enc.size() - 6, 6, "_nvenc") == 0)
			hw_factor = (codec == CodecType::H264) ? 2.35 : 1.85;
		else if (is_hw)
			hw_factor = 1.75;

		int quality = quality_spin->GetValue();
		double q_factor = std::pow(2.0, (18.0 - static_cast<double>(quality)) / 6.0);

		int preset_idx = preset_choice->GetSelection();
		double preset_factor = 1.0;
		if (preset_idx == 0) preset_factor = 1.18;
		else if (preset_idx == 2) preset_factor = 0.94;
		else if (preset_idx == 3) preset_factor = 0.88;

		double est_v_low_bps = 5.5e6 * resolution_scale * codec_factor * hw_factor * q_factor * preset_factor;
		double est_v_high_bps = 10.5e6 * resolution_scale * codec_factor * hw_factor * q_factor * preset_factor;

		// Blend with source bitrate when available (high-bitrate 4K/grainy sources stay heavier)
		if (probe_info.video_bitrate_bps > 100e3) {
			double src_ref = probe_info.video_bitrate_bps * codec_factor * hw_factor * q_factor;
			est_v_low_bps = 0.55 * est_v_low_bps + 0.45 * (src_ref * 0.85);
			est_v_high_bps = 0.55 * est_v_high_bps + 0.45 * (src_ref * 1.45);
		}
		if (est_v_low_bps > est_v_high_bps) std::swap(est_v_low_bps, est_v_high_bps);

		// Audio bitrate
		double audio_bps = 0.0;
		size_t track_count = probe_info.audio_tracks.empty() ? 1 : probe_info.audio_tracks.size();
		bool will_copy_audio = (audio_mode_choice->GetSelection() == 0)
			&& AllAudioCopySupported(SelectedContainer(), probe_info.audio_tracks);
		if (will_copy_audio) {
			for (auto const& t : probe_info.audio_tracks) {
				audio_bps += (t.bitrate_bps > 0.0) ? t.bitrate_bps : 192e3;
			}
			if (probe_info.audio_tracks.empty()) audio_bps = 192e3;
		} else {
			int max_ch = 2;
			for (auto const& t : probe_info.audio_tracks) max_ch = std::max(max_ch, t.channels);
			double per_track = (max_ch <= 2) ? 320e3 : static_cast<double>(std::max(320, std::min(max_ch, 8) * 64)) * 1e3;
			audio_bps = per_track * static_cast<double>(track_count);
		}

		auto low_bytes = static_cast<uint64_t>(((est_v_low_bps + audio_bps) / 8.0) * duration * 1.015);
		auto high_bytes = static_cast<uint64_t>(((est_v_high_bps + audio_bps) / 8.0) * duration * 1.015);

		wxString audio_note;
		if (audio_mode_choice->GetSelection() == 0 && !AllAudioCopySupported(SelectedContainer(), probe_info.audio_tracks)) {
			audio_note = _("Note: Selected container does not support copying the original audio codec; audio will be re-encoded to AAC.");
		}

		wxString est_text;
		if (src_bytes > 0) {
			est_text = fmt_tl(
				"Source: %s  |  Estimated output: ~%s - %s%s",
				FormatBytes(src_bytes), FormatBytes(low_bytes), FormatBytes(high_bytes), wxString());
		} else {
			est_text = fmt_tl(
				"Estimated output: ~%s - %s%s",
				FormatBytes(low_bytes), FormatBytes(high_bytes), wxString());
		}
		size_estimate_label->SetLabel(est_text);
		size_estimate_label->SetToolTip(est_text);
		audio_mode_choice->SetToolTip(audio_mode_choice->GetStringSelection());

		if (audio_note_label) {
			audio_note_label->SetLabel(audio_note);
			audio_note_label->SetToolTip(audio_note);
			audio_note_label->Show(!audio_note.IsEmpty());
		}
		Layout();
	}

	void StartProbeAsync() {
		if (probe_thread.joinable()) {
			cancel_probe.store(true);
			probe_thread.join();
		}
		cancel_probe.store(false);

		std::string cfg_ffmpeg = Trim(from_wx(ffmpeg_path_ctrl->GetValue()));
		fs::path video_p = Utf8ToPath(from_wx(video_path_ctrl->GetValue()));
		probe_summary_label->SetLabel(_("Probing video and FFmpeg encoders..."));

		probe_thread = std::thread([this, cfg_ffmpeg, video_p]() {
			fs::path ff = FindExecutable(cfg_ffmpeg, "ffmpeg");
			fs::path fp = DeriveFFprobePath(ff);
			auto encoders = ProbeAvailableEncoders(ff, &cancel_probe);
			MediaProbeInfo probed = ProbeMediaFile(fp, video_p, &cancel_probe);

			if (cancel_probe.load() || destroyed.load()) return;

			CallAfter([this, ff, fp, encoders = std::move(encoders), probed = std::move(probed)]() {
				if (destroyed.load()) return;
				ffmpeg_path = ff;
				ffprobe_path = fp;
				available_encoders = encoders;
				probe_info = probed;

				if (!ffmpeg_path.empty()) {
					wxString ff_msg = fmt_tl("Ready: %s", to_wx(PathToUtf8(ffmpeg_path)));
					ffmpeg_status_label->SetLabel(ff_msg);
					ffmpeg_status_label->SetToolTip(ff_msg);
				} else {
					wxString ff_msg = _("FFmpeg not found - please install FFmpeg or select ffmpeg executable.");
					ffmpeg_status_label->SetLabel(ff_msg);
					ffmpeg_status_label->SetToolTip(ff_msg);
				}

				if (probe_info.valid) {
					wxString color_str = _("SDR BT.709");
					if (probe_info.detected_color == ColorMode::Hdr10) color_str = _("HDR10 PQ (10-bit)");
					else if (probe_info.detected_color == ColorMode::Hlg) color_str = _("HLG BT.2020 (10-bit)");
					else if (probe_info.is_10bit) color_str = _("SDR (10-bit)");

					wxString audio_str = probe_info.audio_tracks.empty()
						? _("No audio")
						: fmt_tl("%d audio track(s)", static_cast<int>(probe_info.audio_tracks.size()));

					wxString probe_msg = fmt_wx(
						"%dx%d | %.3f fps | %s | %s | %s",
						probe_info.width, probe_info.height, probe_info.fps,
						FormatDuration(probe_info.duration_sec), color_str, audio_str);
					probe_summary_label->SetLabel(probe_msg);
					probe_summary_label->SetToolTip(probe_msg);
				} else if (!video_path_ctrl->GetValue().IsEmpty()) {
					wxString probe_msg = _("Could not probe video metadata (FFprobe unavailable or unsupported file).");
					probe_summary_label->SetLabel(probe_msg);
					probe_summary_label->SetToolTip(probe_msg);
				} else {
					wxString probe_msg = _("No video selected.");
					probe_summary_label->SetLabel(probe_msg);
					probe_summary_label->SetToolTip(probe_msg);
				}

				RefreshEncoderDropdown();
				UpdateContainerDependentOptions();
				UpdateSizeEstimate();
				start_btn->Enable(!encoding.load() && !ffmpeg_path.empty());
				if (sample_estimate_btn)
					sample_estimate_btn->Enable(!encoding.load() && !ffmpeg_path.empty() && probe_info.valid && probe_info.duration_sec > 2.0);
				Layout();
			});
		});
	}

	void SetControlsEnabled(bool enabled) {
		video_path_ctrl->Enable(enabled);
		browse_video_btn->Enable(enabled);
		sub_current_radio->Enable(enabled);
		sub_external_radio->Enable(enabled);
		sub_path_ctrl->Enable(enabled && sub_external_radio->GetValue());
		browse_sub_btn->Enable(enabled && sub_external_radio->GetValue());
		same_dir_cb->Enable(enabled);
		output_dir_ctrl->Enable(enabled && !same_dir_cb->GetValue());
		browse_dir_btn->Enable(enabled && !same_dir_cb->GetValue());
		output_name_ctrl->Enable(enabled);
		container_choice->Enable(enabled);
		color_mode_choice->Enable(enabled);
		codec_choice->Enable(enabled && EffectiveColorMode() == ColorMode::Sdr);
		encoder_choice->Enable(enabled);
		preset_choice->Enable(enabled);
		quality_slider->Enable(enabled);
		quality_spin->Enable(enabled);
		audio_mode_choice->Enable(enabled);
		strip_metadata_cb->Enable(enabled);
		fonts_dir_ctrl->Enable(enabled);
		browse_fonts_btn->Enable(enabled);
		ffmpeg_path_ctrl->Enable(enabled);
		browse_ffmpeg_btn->Enable(enabled);
		UpdateContainerDependentOptions();

		start_btn->Enable(enabled && !ffmpeg_path.empty());
		if (sample_estimate_btn)
			sample_estimate_btn->Enable(enabled && !ffmpeg_path.empty() && probe_info.valid && probe_info.duration_sec > 2.0);
		cancel_btn->Enable(!enabled);
		close_btn->Enable(enabled);
	}

	void OnSampleEstimate(wxCommandEvent &) {
		if (encoding.load() || ffmpeg_path.empty() || !probe_info.valid || probe_info.duration_sec <= 1.0)
			return;

		fs::path input_video = Utf8ToPath(Trim(from_wx(video_path_ctrl->GetValue())));
		std::error_code ec;
		if (input_video.empty() || !fs::is_regular_file(input_video, ec)) return;

		double total_dur = probe_info.duration_sec;
		double sample_dur = std::min(3.0, std::max(1.0, total_dur * 0.2));
		double seek_sec = std::max(0.0, total_dur * 0.35);
		if (seek_sec + sample_dur > total_dur) seek_sec = std::max(0.0, total_dur - sample_dur);

		bool main10 = OutputIs10Bit();
		std::string encoder = ResolvedEncoderName();
		int preset_idx = preset_choice->GetSelection();
		int quality = quality_spin->GetValue();
		ContainerType container = SelectedContainer();
		bool copy_audio = (audio_mode_choice->GetSelection() == 0)
			&& AllAudioCopySupported(container, probe_info.audio_tracks);
		uint64_t src_bytes = probe_info.file_size_bytes;

		auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
		fs::path sample_out = fs::temp_directory_path(ec)
			/ ("aegisub_sample_" + std::to_string(stamp) + ContainerExtension(container));

		std::vector<std::string> args = {
			"-hide_banner", "-nostdin", "-y",
			"-ss", std::to_string(seek_sec),
			"-t", std::to_string(sample_dur),
			"-i", PathToUtf8(input_video),
			"-map", "0:V:0", "-map", "0:a?"
		};
		std::string q_str = std::to_string(quality);
		args.insert(args.end(), {"-c:v", encoder});
		if (encoder.size() > 6 && encoder.compare(encoder.size() - 6, 6, "_nvenc") == 0) {
			args.insert(args.end(), {
				"-preset", NvencPresetFromIndex(preset_idx),
				"-rc", "vbr", "-cq", q_str, "-b:v", "0",
				"-spatial-aq", "1", "-temporal-aq", "1"
			});
		} else if (encoder == "libx264" || encoder == "libx265") {
			args.insert(args.end(), {"-preset", SoftwarePresetFromIndex(preset_idx), "-crf", q_str});
		} else if (encoder == "libsvtav1") {
			const char *svt_p = (preset_idx == 0) ? "8" : (preset_idx == 1 ? "6" : (preset_idx == 2 ? "5" : "4"));
			args.insert(args.end(), {"-preset", svt_p, "-crf", q_str});
		} else if (encoder == "libaom-av1") {
			const char *aom_u = (preset_idx == 0) ? "8" : (preset_idx == 1 ? "6" : (preset_idx == 2 ? "5" : "4"));
			args.insert(args.end(), {"-cpu-used", aom_u, "-crf", q_str, "-b:v", "0"});
		} else if (encoder.size() > 4 && encoder.compare(encoder.size() - 4, 4, "_qsv") == 0) {
			args.insert(args.end(), {"-preset", QsvPresetFromIndex(preset_idx), "-global_quality", q_str});
		} else if (encoder.size() > 4 && encoder.compare(encoder.size() - 4, 4, "_amf") == 0) {
			args.insert(args.end(), {"-quality", AmfQualityFromIndex(preset_idx), "-rc", "cqp", "-qp_i", q_str, "-qp_p", q_str});
		} else if (encoder.size() > 13 && encoder.compare(encoder.size() - 13, 13, "_videotoolbox") == 0) {
			args.insert(args.end(), {"-allow_sw", "0", "-q:v", std::to_string(std::max(1, 100 - quality))});
		}
		if (main10) {
			bool is_sw = (encoder == "libx265" || encoder == "libsvtav1" || encoder == "libaom-av1");
			args.insert(args.end(), {"-pix_fmt", is_sw ? "yuv420p10le" : "p010le"});
		} else {
			args.insert(args.end(), {"-pix_fmt", "yuv420p"});
		}

		if (copy_audio)
			args.insert(args.end(), {"-c:a", "copy"});
		else if (container == ContainerType::WebM)
			args.insert(args.end(), {"-c:a", "libopus", "-b:a", "192k"});
		else
			args.insert(args.end(), {"-c:a", "aac", "-b:a", AacBitrateForTracks(probe_info.audio_tracks)});

		args.push_back(PathToUtf8(sample_out));

		sample_estimate_btn->Enable(false);
		wxString busy_txt = _("Sampling 3s clip for accurate size estimate...");
		size_estimate_label->SetLabel(busy_txt);
		size_estimate_label->SetToolTip(busy_txt);

		if (probe_thread.joinable()) {
			cancel_probe.store(true);
			probe_thread.join();
		}
		cancel_probe.store(false);

		fs::path ff_exec = ffmpeg_path;
		probe_thread = std::thread([this, ff_exec, args = std::move(args), sample_out, total_dur, sample_dur, src_bytes]() {
			auto res = RunExternalProcess(ff_exec, args, &cancel_probe);
			std::error_code ec2;
			uint64_t sample_bytes = 0;
			if (res.exit_code == 0 && fs::is_regular_file(sample_out, ec2))
				sample_bytes = fs::file_size(sample_out, ec2);
			fs::remove(sample_out, ec2);

			if (cancel_probe.load() || destroyed.load()) return;

			CallAfter([this, sample_bytes, total_dur, sample_dur, src_bytes]() {
				if (destroyed.load()) return;
				sample_estimate_btn->Enable(!encoding.load() && !ffmpeg_path.empty() && probe_info.valid);
				if (sample_bytes > 0) {
					double est = static_cast<double>(sample_bytes) * (total_dur / sample_dur);
					auto low = static_cast<uint64_t>(est * 0.85);
					auto high = static_cast<uint64_t>(est * 1.15);
					wxString txt = src_bytes > 0
						? fmt_tl("Source: %s  |  Sampled estimate: ~%s - %s", FormatBytes(src_bytes), FormatBytes(low), FormatBytes(high))
						: fmt_tl("Sampled estimate: ~%s - %s", FormatBytes(low), FormatBytes(high));
					size_estimate_label->SetLabel(txt);
					size_estimate_label->SetToolTip(txt);
				} else {
					UpdateSizeEstimate();
				}
				Layout();
			});
		});
	}

	std::vector<std::string> BuildFFmpegArgs(
		fs::path const& input_video,
		fs::path const& subtitle_file,
		fs::path const& temp_output,
		ColorMode mode,
		bool main10,
		std::string const& encoder,
		int preset_idx,
		int quality,
		ContainerType container,
		bool copy_audio,
		bool preserve_soft_subs,
		bool preserve_attachments,
		bool strip_metadata
	) const {
		std::vector<std::string> args = {"-hide_banner", "-nostdin", "-y", "-i", PathToUtf8(input_video)};

		args.insert(args.end(), {"-map", "0:V:0", "-map", "0:a?"});
		if (preserve_soft_subs && container == ContainerType::Mkv)
			args.insert(args.end(), {"-map", "0:s?", "-c:s", "copy"});
		if (preserve_attachments && container == ContainerType::Mkv && !strip_metadata)
			args.insert(args.end(), {"-map", "0:t?", "-c:t", "copy"});

		if (strip_metadata) {
			args.insert(args.end(), {"-map_metadata", "-1", "-map_chapters", "-1"});
		} else {
			args.insert(args.end(), {"-map_metadata", "0", "-map_chapters", "0"});
		}

		// Subtitle & video filter chain
		std::string filter_pix = main10 ? "yuv420p10le" : "yuv420p";
		std::string sub_ext = ToLowerAscii(PathToUtf8(subtitle_file.extension()));
		std::string escaped_sub = EscapeFFmpegFilterPath(subtitle_file);
		std::string sub_filter = (sub_ext == ".srt")
			? ("subtitles=filename='" + escaped_sub + "'")
			: ("ass=filename='" + escaped_sub + "'");
		fs::path fonts_dir = Utf8ToPath(Trim(from_wx(fonts_dir_ctrl->GetValue())));
		std::error_code f_ec;
		if (!fonts_dir.empty() && fs::is_directory(fonts_dir, f_ec)) {
			sub_filter += ":fontsdir='" + EscapeFFmpegFilterPath(fonts_dir) + "'";
		}

		std::string vf;
		if (probe_info.valid && ((probe_info.width % 2) != 0 || (probe_info.height % 2) != 0)) {
			vf += "scale=trunc(iw/2)*2:trunc(ih/2)*2,";
		}
		if (mode == ColorMode::HdrToSdr) {
			vf += "zscale=t=linear:npl=100,format=gbrpf32le,zscale=p=bt709,tonemap=tonemap=hable:desat=0,zscale=t=bt709:m=bt709:r=tv,";
		}
		vf += "format=" + filter_pix + "," + sub_filter + ",format=" + filter_pix;
		args.insert(args.end(), {"-vf", vf});

		args.insert(args.end(), {"-fps_mode", "passthrough"});

		// Encoder arguments
		std::string q_str = std::to_string(quality);
		args.insert(args.end(), {"-c:v", encoder});
		if (encoder.size() > 6 && encoder.compare(encoder.size() - 6, 6, "_nvenc") == 0) {
			args.insert(args.end(), {
				"-preset", NvencPresetFromIndex(preset_idx),
				"-rc", "vbr",
				"-cq", q_str,
				"-b:v", "0",
				"-spatial-aq", "1",
				"-temporal-aq", "1"
			});
		} else if (encoder == "libx264" || encoder == "libx265") {
			args.insert(args.end(), {"-preset", SoftwarePresetFromIndex(preset_idx), "-crf", q_str});
		} else if (encoder == "libsvtav1") {
			const char *svt_p = (preset_idx == 0) ? "8" : (preset_idx == 1 ? "6" : (preset_idx == 2 ? "5" : "4"));
			args.insert(args.end(), {"-preset", svt_p, "-crf", q_str});
		} else if (encoder == "libaom-av1") {
			const char *aom_u = (preset_idx == 0) ? "8" : (preset_idx == 1 ? "6" : (preset_idx == 2 ? "5" : "4"));
			args.insert(args.end(), {"-cpu-used", aom_u, "-crf", q_str, "-b:v", "0"});
		} else if (encoder.size() > 4 && encoder.compare(encoder.size() - 4, 4, "_qsv") == 0) {
			args.insert(args.end(), {"-preset", QsvPresetFromIndex(preset_idx), "-global_quality", q_str});
		} else if (encoder.size() > 4 && encoder.compare(encoder.size() - 4, 4, "_amf") == 0) {
			args.insert(args.end(), {"-quality", AmfQualityFromIndex(preset_idx), "-rc", "cqp", "-qp_i", q_str, "-qp_p", q_str});
		} else if (encoder.size() > 13 && encoder.compare(encoder.size() - 13, 13, "_videotoolbox") == 0) {
			int vt_q = std::max(1, 100 - quality);
			args.insert(args.end(), {"-allow_sw", "0", "-realtime", preset_idx == 0 ? "1" : "0", "-q:v", std::to_string(vt_q)});
		}

		bool is_hevc = (encoder == "libx265" || encoder.rfind("hevc_", 0) == 0);
		bool is_av1 = (encoder == "libsvtav1" || encoder == "libaom-av1" || encoder.rfind("av1_", 0) == 0);
		if (main10) {
			bool is_sw = (encoder == "libx265" || encoder == "libsvtav1" || encoder == "libaom-av1");
			if (is_hevc)
				args.insert(args.end(), {"-profile:v", "main10"});
			args.insert(args.end(), {"-pix_fmt", is_sw ? "yuv420p10le" : "p010le"});
		} else {
			args.insert(args.end(), {"-pix_fmt", "yuv420p"});
		}

		// Color metadata
		if (mode == ColorMode::Hdr10) {
			args.insert(args.end(), {
				"-color_primaries", "bt2020",
				"-color_trc", "smpte2084",
				"-colorspace", "bt2020nc",
				"-color_range", "tv"
			});
			if (encoder == "libx265") {
				std::string x265p = "colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:range=limited";
				if (probe_info.mastering.valid)
					x265p += ":master-display=" + FormatMasteringDisplayX265(probe_info.mastering);
				if (probe_info.max_cll > 0 && probe_info.max_fall > 0)
					x265p += ":max-cll=" + std::to_string(probe_info.max_cll) + "," + std::to_string(probe_info.max_fall);
				args.insert(args.end(), {"-x265-params", x265p});
			}
			if (is_hevc)
				args.insert(args.end(), {"-bsf:v", "hevc_metadata=video_full_range_flag=0:colour_primaries=9:transfer_characteristics=16:matrix_coefficients=9"});
		} else if (mode == ColorMode::Hlg) {
			args.insert(args.end(), {
				"-color_primaries", "bt2020",
				"-color_trc", "arib-std-b67",
				"-colorspace", "bt2020nc",
				"-color_range", "tv"
			});
			if (is_hevc)
				args.insert(args.end(), {"-bsf:v", "hevc_metadata=video_full_range_flag=0:colour_primaries=9:transfer_characteristics=18:matrix_coefficients=9"});
		} else {
			args.insert(args.end(), {
				"-color_primaries", "bt709",
				"-color_trc", "bt709",
				"-colorspace", "bt709",
				"-color_range", "tv"
			});
			if (!is_av1) {
				args.insert(args.end(), {
					"-bsf:v", is_hevc
						? "hevc_metadata=video_full_range_flag=0:colour_primaries=1:transfer_characteristics=1:matrix_coefficients=1"
						: "h264_metadata=video_full_range_flag=0:colour_primaries=1:transfer_characteristics=1:matrix_coefficients=1"
				});
			}
		}

		// Audio
		if (copy_audio) {
			args.insert(args.end(), {"-c:a", "copy"});
		} else if (container == ContainerType::WebM) {
			args.insert(args.end(), {"-c:a", "libopus", "-b:a", "192k"});
		} else {
			args.insert(args.end(), {"-c:a", "aac", "-b:a", AacBitrateForTracks(probe_info.audio_tracks)});
		}

		if (container == ContainerType::Mp4 || container == ContainerType::Mov)
			args.insert(args.end(), {"-movflags", "+faststart"});

		args.insert(args.end(), {
			"-nostats",
			"-stats_period", "0.5",
			"-progress", "pipe:1",
			PathToUtf8(temp_output)
		});
		return args;
	}

	void OnStartExport(wxCommandEvent &) {
		if (encoding.load()) return;

		if (ffmpeg_path.empty()) {
			wxMessageBox(_("FFmpeg executable was not found. Please select ffmpeg in the FFmpeg path field."),
				_("Export Hardsub Video"), wxOK | wxICON_ERROR, this);
			return;
		}

		fs::path input_video = Utf8ToPath(Trim(from_wx(video_path_ctrl->GetValue())));
		std::error_code ec;
		if (input_video.empty() || !fs::is_regular_file(input_video, ec)) {
			wxMessageBox(_("Please select a valid source video file."),
				_("Export Hardsub Video"), wxOK | wxICON_ERROR, this);
			return;
		}

		fs::path output_path = ResolvedOutputPath();
		if (output_path.empty()) {
			wxMessageBox(_("Please specify an output directory and file name."),
				_("Export Hardsub Video"), wxOK | wxICON_ERROR, this);
			return;
		}

		if (PathsReferToSameFile(input_video, output_path)) {
			wxMessageBox(_("Output file cannot be the same as the source video file."),
				_("Export Hardsub Video"), wxOK | wxICON_ERROR, this);
			return;
		}

		if (fs::exists(output_path, ec)) {
			int ans = wxMessageBox(
				fmt_tl("Output file already exists:\n%s\n\nOverwrite it?", to_wx(PathToUtf8(output_path))),
				_("Export Hardsub Video"), wxYES_NO | wxICON_QUESTION, this);
			if (ans != wxYES) return;
		}

		// Ensure output directory exists
		if (!output_path.parent_path().empty()) {
			fs::create_directories(output_path.parent_path(), ec);
			if (ec) {
				wxMessageBox(fmt_tl("Could not create output directory:\n%s", to_wx(PathToUtf8(output_path.parent_path()))),
					_("Export Hardsub Video"), wxOK | wxICON_ERROR, this);
				return;
			}
		}

		// Prepare subtitle file
		fs::path subtitle_file;
		bool delete_temp_sub = false;
		if (sub_current_radio->GetValue()) {
			auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
			subtitle_file = fs::temp_directory_path(ec) / ("aegisub_hardsub_" + std::to_string(stamp) + ".ass");
			try {
				AssExporter exporter(c);
				exporter.Export(StdPathToAgi(subtitle_file), "UTF-8", this);
				delete_temp_sub = true;
			} catch (agi::Exception const& err) {
				wxMessageBox(to_wx(err.GetMessage()), _("Export Hardsub Video"), wxOK | wxICON_ERROR, this);
				return;
			} catch (...) {
				wxMessageBox(_("Failed to export current subtitles to a temporary ASS file."),
					_("Export Hardsub Video"), wxOK | wxICON_ERROR, this);
				return;
			}
		} else {
			subtitle_file = Utf8ToPath(Trim(from_wx(sub_path_ctrl->GetValue())));
			if (subtitle_file.empty() || !fs::is_regular_file(subtitle_file, ec)) {
				wxMessageBox(_("Please select a valid external subtitle file (.ass / .ssa / .srt)."),
					_("Export Hardsub Video"), wxOK | wxICON_ERROR, this);
				return;
			}
		}

		SavePreferences();

		ColorMode mode = EffectiveColorMode();
		bool main10 = OutputIs10Bit();
		std::string encoder = ResolvedEncoderName();
		int preset_idx = preset_choice->GetSelection();
		int quality = quality_spin->GetValue();
		ContainerType container = SelectedContainer();
		bool copy_audio = (audio_mode_choice->GetSelection() == 0)
			&& AllAudioCopySupported(container, probe_info.audio_tracks);
		bool preserve_soft_subs = preserve_soft_subs_cb->GetValue();
		bool preserve_attachments = preserve_attachments_cb->GetValue();
		bool strip_metadata = strip_metadata_cb->GetValue();
		double total_duration = probe_info.duration_sec;
		if (total_duration <= 0.0 && c->project->VideoProvider()) {
			auto *vp = c->project->VideoProvider();
			if (vp->GetFrameCount() > 0 && vp->GetFPS().FPS() > 0.0)
				total_duration = static_cast<double>(vp->GetFrameCount()) / vp->GetFPS().FPS();
		}

		auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
		fs::path temp_output = output_path.parent_path()
			/ (PathToUtf8(output_path.stem()) + ".aegisub_tmp_" + std::to_string(stamp) + ContainerExtension(container));

		auto args = BuildFFmpegArgs(
			input_video, subtitle_file, temp_output,
			mode, main10, encoder, preset_idx, quality,
			container, copy_audio, preserve_soft_subs, preserve_attachments, strip_metadata);

		log_ctrl->Clear();
		progress_gauge->SetValue(0);
		status_label->SetLabel(_("Starting FFmpeg..."));
		open_folder_btn->Enable(false);
		last_completed_output.clear();

		cancel_export.store(false);
		encoding.store(true);
		SetControlsEnabled(false);

		if (worker_thread.joinable()) worker_thread.join();

		fs::path ff_exec = ffmpeg_path;
		worker_thread = std::thread([this, ff_exec, args = std::move(args), temp_output, output_path, subtitle_file, delete_temp_sub, total_duration]() {
			auto start_time = std::chrono::steady_clock::now();
			double current_sec = 0.0;
			std::string current_speed;

			auto res = RunExternalProcess(
				ff_exec, args, &cancel_export,
				[&](std::string const& line) {
					if (destroyed.load()) return;
					if (line.rfind("out_time_us=", 0) == 0) {
						try {
							double us = std::stod(line.substr(12));
							if (us >= 0.0) current_sec = us / 1e6;
						} catch (...) {}
					} else if (line.rfind("out_time_ms=", 0) == 0) {
						try {
							double us = std::stod(line.substr(12));
							if (us >= 0.0) current_sec = us / 1e6;
						} catch (...) {}
					} else if (line.rfind("speed=", 0) == 0) {
						current_speed = Trim(line.substr(6));
					} else if (line == "progress=continue" || line == "progress=end") {
						int pct = 0;
						double eta = -1.0;
						if (total_duration > 0.0) {
							double ratio = std::clamp(current_sec / total_duration, 0.0, 1.0);
							pct = static_cast<int>(std::lround(ratio * 100.0));
							auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
							if (ratio > 0.01 && elapsed > 0.5)
								eta = elapsed * (1.0 - ratio) / ratio;
						}
						double cur = current_sec;
						std::string spd = current_speed;
						CallAfter([this, pct, cur, total_duration, spd, eta]() {
							if (destroyed.load()) return;
							progress_gauge->SetValue(pct);
							wxString msg;
							if (total_duration > 0.0) {
								msg = fmt_tl("Encoding: %d%% | %s / %s", pct, FormatDuration(cur), FormatDuration(total_duration));
							} else {
								msg = fmt_tl("Encoding: %s", FormatDuration(cur));
							}
							if (!spd.empty() && spd != "N/A")
								msg += fmt_wx(" | %s", to_wx(spd));
							if (eta >= 0.0)
								msg += fmt_tl(" | ETA %s", FormatDuration(eta));
							status_label->SetLabel(msg);
						});
					}
				},
				[&](std::string const& err_line) {
					if (destroyed.load()) return;
					CallAfter([this, err_line]() {
						if (destroyed.load()) return;
						log_ctrl->AppendText(to_wx(err_line) + "\n");
					});
				}
			);

			std::error_code ec;
			if (delete_temp_sub)
				fs::remove(subtitle_file, ec);

			bool success = !res.cancelled && res.exit_code == 0 && fs::is_regular_file(temp_output, ec);
			std::string final_err = res.error_message;
			uint64_t final_size = 0;

			if (success) {
				fs::remove(output_path, ec);
				ec.clear();
				fs::rename(temp_output, output_path, ec);
				if (ec) {
					success = false;
					final_err = "Failed to move temporary file to destination: " + ec.message();
					fs::remove(temp_output, ec);
				} else {
					final_size = fs::file_size(output_path, ec);
				}
			} else {
				fs::remove(temp_output, ec);
			}

			CallAfter([this, success, cancelled = res.cancelled, exit_code = res.exit_code, final_err, output_path, final_size]() {
				if (destroyed.load()) return;
				encoding.store(false);
				SetControlsEnabled(true);

				if (cancelled) {
					progress_gauge->SetValue(0);
					status_label->SetLabel(_("Export cancelled."));
				} else if (success) {
					progress_gauge->SetValue(100);
					last_completed_output = output_path;
					open_folder_btn->Enable(true);
					status_label->SetLabel(fmt_tl("Done! Output size: %s", FormatBytes(final_size)));
				} else {
					wxString msg = final_err.empty()
						? fmt_tl("FFmpeg failed (exit code %d). Check the log below for details.", exit_code)
						: to_wx(final_err);
					status_label->SetLabel(msg);
					wxMessageBox(msg, _("Export Hardsub Video"), wxOK | wxICON_ERROR, this);
				}
			});
		});
	}

	void OnCancelExport(wxCommandEvent &) {
		if (encoding.load()) {
			cancel_export.store(true);
			status_label->SetLabel(_("Cancelling..."));
			cancel_btn->Enable(false);
		}
	}

	void OnCloseWindow(wxCloseEvent &evt) {
		if (encoding.load()) {
			int ans = wxMessageBox(
				_("A video export is currently in progress. Cancel it and close?"),
				_("Export Hardsub Video"), wxYES_NO | wxICON_WARNING, this);
			if (ans != wxYES) {
				evt.Veto();
				return;
			}
			cancel_export.store(true);
		}
		SavePreferences();
		evt.Skip();
	}

public:
	DialogExportVideo(agi::Context *c)
	: wxDialog(c->parent, -1, _("Export Hardsub Video"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
	, c(c)
	{
		preferred_encoder_name = OPT_GET("Tool/Export Video/Encoder")->GetString();

		auto *main_sizer = new wxBoxSizer(wxVERTICAL);

		// 1. Input Section
		auto *input_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Input"));
		auto *input_parent = input_box->GetStaticBox();
		auto *input_grid = new wxFlexGridSizer(3, 6, 8);
		input_grid->AddGrowableCol(1, 1);

		input_grid->Add(new wxStaticText(input_parent, -1, _("Source video:")), 0, wxALIGN_CENTER_VERTICAL);
		video_path_ctrl = new wxTextCtrl(input_parent, -1, wxEmptyString, wxDefaultPosition, wxSize(380, -1));
		if (!c->project->VideoName().empty())
			video_path_ctrl->SetValue(AgiPathToWx(c->project->VideoName()));
		browse_video_btn = new wxButton(input_parent, -1, _("Browse..."));
		input_grid->Add(video_path_ctrl, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);
		input_grid->Add(browse_video_btn, 0, wxALIGN_CENTER_VERTICAL);

		input_grid->AddSpacer(0);
		probe_summary_label = new wxStaticText(input_parent, -1, _("Waiting for video info..."));
		input_grid->Add(probe_summary_label, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);
		input_grid->AddSpacer(0);

		input_grid->Add(new wxStaticText(input_parent, -1, _("Subtitles:")), 0, wxALIGN_CENTER_VERTICAL);
		auto *sub_radio_sizer = new wxBoxSizer(wxHORIZONTAL);
		sub_current_radio = new wxRadioButton(input_parent, -1, _("Current script in Aegisub"), wxDefaultPosition, wxDefaultSize, wxRB_GROUP);
		sub_external_radio = new wxRadioButton(input_parent, -1, _("External file:"));
		sub_current_radio->SetValue(true);
		sub_radio_sizer->Add(sub_current_radio, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, 12);
		sub_radio_sizer->Add(sub_external_radio, 0, wxALIGN_CENTER_VERTICAL);
		input_grid->Add(sub_radio_sizer, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);
		input_grid->AddSpacer(0);

		input_grid->AddSpacer(0);
		sub_path_ctrl = new wxTextCtrl(input_parent, -1);
		sub_path_ctrl->Enable(false);
		browse_sub_btn = new wxButton(input_parent, -1, _("Browse..."));
		browse_sub_btn->Enable(false);
		input_grid->Add(sub_path_ctrl, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);
		input_grid->Add(browse_sub_btn, 0, wxALIGN_CENTER_VERTICAL);

		input_box->Add(input_grid, 1, wxALL | wxEXPAND, 6);
		main_sizer->Add(input_box, 0, wxLEFT | wxRIGHT | wxTOP | wxEXPAND, 8);

		// 2. Output Section
		auto *output_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Output"));
		auto *output_parent = output_box->GetStaticBox();
		auto *output_grid = new wxFlexGridSizer(3, 6, 8);
		output_grid->AddGrowableCol(1, 1);

		same_dir_cb = new wxCheckBox(output_parent, -1, _("Export to the same folder as the source video"));
		same_dir_cb->SetValue(OPT_GET("Tool/Export Video/Same As Source Dir")->GetBool());
		output_box->Add(same_dir_cb, 0, wxLEFT | wxRIGHT | wxTOP, 6);

		output_grid->Add(new wxStaticText(output_parent, -1, _("Output folder:")), 0, wxALIGN_CENTER_VERTICAL);
		output_dir_ctrl = new wxTextCtrl(output_parent, -1, to_wx(OPT_GET("Tool/Export Video/Output Dir")->GetString()));
		browse_dir_btn = new wxButton(output_parent, -1, _("Browse..."));
		output_grid->Add(output_dir_ctrl, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);
		output_grid->Add(browse_dir_btn, 0, wxALIGN_CENTER_VERTICAL);

		output_grid->Add(new wxStaticText(output_parent, -1, _("File name:")), 0, wxALIGN_CENTER_VERTICAL);
		output_name_ctrl = new wxTextCtrl(output_parent, -1);
		wxArrayString containers;
		containers.Add("MP4 (.mp4)");
		containers.Add("MKV (.mkv)");
		containers.Add("MOV (.mov)");
		containers.Add("WebM (.webm)");
		container_choice = new wxChoice(output_parent, -1, wxDefaultPosition, wxDefaultSize, containers);
		container_choice->SetSelection(std::clamp(static_cast<int>(OPT_GET("Tool/Export Video/Container")->GetInt()), 0, 3));
		output_grid->Add(output_name_ctrl, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);
		output_grid->Add(container_choice, 0, wxALIGN_CENTER_VERTICAL);

		output_box->Add(output_grid, 1, wxALL | wxEXPAND, 6);
		main_sizer->Add(output_box, 0, wxLEFT | wxRIGHT | wxTOP | wxEXPAND, 8);

		// 3. Encoding Settings Section
		auto *enc_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Encoding Settings"));
		auto *enc_parent = enc_box->GetStaticBox();
		auto *enc_grid = new wxFlexGridSizer(4, 6, 10);
		enc_grid->AddGrowableCol(1, 1);
		enc_grid->AddGrowableCol(3, 1);

		wxArrayString color_modes;
		color_modes.Add(_("Auto (Preserve source)"));
		color_modes.Add(_("SDR (BT.709 | 8-bit)"));
		color_modes.Add(_("HDR10 (PQ | 10-bit)"));
		color_modes.Add(_("HLG (BT.2020 | 10-bit)"));
		color_modes.Add(_("HDR -> SDR (BT.709 tone-map)"));
		color_mode_choice = new wxChoice(enc_parent, -1, wxDefaultPosition, wxDefaultSize, color_modes);
		color_mode_choice->SetSelection(std::clamp(static_cast<int>(OPT_GET("Tool/Export Video/Color Mode")->GetInt()), 0, 4));

		wxArrayString codecs;
		codecs.Add("H.264 (AVC)");
		codecs.Add("HEVC (H.265)");
		codecs.Add("AV1");
		codec_choice = new wxChoice(enc_parent, -1, wxDefaultPosition, wxDefaultSize, codecs);
		codec_choice->SetSelection(std::clamp(static_cast<int>(OPT_GET("Tool/Export Video/Codec")->GetInt()), 0, 2));

		enc_grid->Add(new wxStaticText(enc_parent, -1, _("Color mode:")), 0, wxALIGN_CENTER_VERTICAL);
		enc_grid->Add(color_mode_choice, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);
		enc_grid->Add(new wxStaticText(enc_parent, -1, _("Video codec:")), 0, wxALIGN_CENTER_VERTICAL);
		enc_grid->Add(codec_choice, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);

		encoder_choice = new wxChoice(enc_parent, -1);
		encoder_choice->Append(_("Auto"));
		encoder_choice->SetSelection(0);
		encoder_choice_values.push_back("auto");

		wxArrayString presets;
		presets.Add(_("Fast (p2)"));
		presets.Add(_("Balanced (p4)"));
		presets.Add(_("High quality (p5)"));
		presets.Add(_("Best quality (p7)"));
		preset_choice = new wxChoice(enc_parent, -1, wxDefaultPosition, wxDefaultSize, presets);
		preset_choice->SetSelection(std::clamp(static_cast<int>(OPT_GET("Tool/Export Video/Preset")->GetInt()), 0, 3));

		enc_grid->Add(new wxStaticText(enc_parent, -1, _("Encoder:")), 0, wxALIGN_CENTER_VERTICAL);
		enc_grid->Add(encoder_choice, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);
		enc_grid->Add(new wxStaticText(enc_parent, -1, _("Speed preset:")), 0, wxALIGN_CENTER_VERTICAL);
		enc_grid->Add(preset_choice, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);

		int init_q = std::clamp(static_cast<int>(OPT_GET("Tool/Export Video/Quality")->GetInt()), 12, 32);
		auto *q_sizer = new wxBoxSizer(wxHORIZONTAL);
		quality_slider = new wxSlider(enc_parent, -1, init_q, 12, 32);
		quality_spin = new wxSpinCtrl(enc_parent, -1, fmt_wx("%d", init_q), wxDefaultPosition, wxSize(60, -1), wxSP_ARROW_KEYS, 12, 32, init_q);
		q_sizer->Add(quality_slider, 1, wxEXPAND | wxRIGHT | wxALIGN_CENTER_VERTICAL, 6);
		q_sizer->Add(quality_spin, 0, wxALIGN_CENTER_VERTICAL);

		wxArrayString audio_modes;
		audio_modes.Add(_("Copy original (no re-encode)"));
		audio_modes.Add(_("Re-encode to AAC (320 kbps+)"));
		audio_mode_choice = new wxChoice(enc_parent, -1, wxDefaultPosition, wxDefaultSize, audio_modes);
		audio_mode_choice->SetSelection(std::clamp(static_cast<int>(OPT_GET("Tool/Export Video/Audio Mode")->GetInt()), 0, 1));

		enc_grid->Add(new wxStaticText(enc_parent, -1, _("Quality (CRF/CQ):")), 0, wxALIGN_CENTER_VERTICAL);
		enc_grid->Add(q_sizer, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);
		enc_grid->Add(new wxStaticText(enc_parent, -1, _("Audio:")), 0, wxALIGN_CENTER_VERTICAL);
		enc_grid->Add(audio_mode_choice, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);

		enc_box->Add(enc_grid, 0, wxALL | wxEXPAND, 6);

		auto *opt_row = new wxBoxSizer(wxHORIZONTAL);
		preserve_soft_subs_cb = new wxCheckBox(enc_parent, -1, _("Keep soft subtitles (MKV)"));
		preserve_soft_subs_cb->SetValue(OPT_GET("Tool/Export Video/Preserve Soft Subtitles")->GetBool());
		preserve_attachments_cb = new wxCheckBox(enc_parent, -1, _("Keep attachments/fonts (MKV)"));
		preserve_attachments_cb->SetValue(OPT_GET("Tool/Export Video/Preserve Attachments")->GetBool());
		strip_metadata_cb = new wxCheckBox(enc_parent, -1, _("Strip source metadata"));
		strip_metadata_cb->SetValue(OPT_GET("Tool/Export Video/Strip Metadata")->GetBool());
		opt_row->Add(preserve_soft_subs_cb, 0, wxRIGHT, 12);
		opt_row->Add(preserve_attachments_cb, 0, wxRIGHT, 12);
		opt_row->Add(strip_metadata_cb, 0);
		enc_box->Add(opt_row, 0, wxLEFT | wxRIGHT | wxBOTTOM, 6);

		// Fonts dir & FFmpeg path rows
		auto *ff_grid = new wxFlexGridSizer(3, 4, 8);
		ff_grid->AddGrowableCol(1, 1);
		ff_grid->Add(new wxStaticText(enc_parent, -1, _("Fonts folder:")), 0, wxALIGN_CENTER_VERTICAL);
		fonts_dir_ctrl = new wxTextCtrl(enc_parent, -1, to_wx(OPT_GET("Tool/Export Video/Fonts Dir")->GetString()));
		fonts_dir_ctrl->SetHint(_("Optional: extra folder containing .ttf / .otf fonts"));
		browse_fonts_btn = new wxButton(enc_parent, -1, _("Browse..."));
		ff_grid->Add(fonts_dir_ctrl, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);
		ff_grid->Add(browse_fonts_btn, 0, wxALIGN_CENTER_VERTICAL);

		ff_grid->Add(new wxStaticText(enc_parent, -1, _("FFmpeg path:")), 0, wxALIGN_CENTER_VERTICAL);
		ffmpeg_path_ctrl = new wxTextCtrl(enc_parent, -1, to_wx(OPT_GET("Tool/Export Video/FFmpeg Path")->GetString()));
		ffmpeg_path_ctrl->SetHint(_("Leave empty to auto-detect from PATH"));
		browse_ffmpeg_btn = new wxButton(enc_parent, -1, _("Browse..."));
		ff_grid->Add(ffmpeg_path_ctrl, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);
		ff_grid->Add(browse_ffmpeg_btn, 0, wxALIGN_CENTER_VERTICAL);
		ff_grid->AddSpacer(0);
		ffmpeg_status_label = new wxStaticText(enc_parent, -1, _("Detecting FFmpeg..."));
		ff_grid->Add(ffmpeg_status_label, 1, wxEXPAND | wxALIGN_CENTER_VERTICAL);
		ff_grid->AddSpacer(0);
		enc_box->Add(ff_grid, 0, wxLEFT | wxRIGHT | wxBOTTOM | wxEXPAND, 6);

		main_sizer->Add(enc_box, 0, wxLEFT | wxRIGHT | wxTOP | wxEXPAND, 8);

		// 4. Estimated Size & Progress Section
		auto *prog_box = new wxStaticBoxSizer(wxVERTICAL, this, _("Estimate & Progress"));
		auto *prog_parent = prog_box->GetStaticBox();

		auto *est_row = new wxBoxSizer(wxHORIZONTAL);
		size_estimate_label = new wxStaticText(prog_parent, -1, _("Estimated output size: -"));
		wxFont bold_font = size_estimate_label->GetFont();
		bold_font.MakeBold();
		size_estimate_label->SetFont(bold_font);
		sample_estimate_btn = new wxButton(prog_parent, -1, _("Sample Estimate (3s)"));
		sample_estimate_btn->Enable(false);
		sample_estimate_btn->SetToolTip(_("Encode a 3-second clip using the exact selected encoder and settings to estimate final size accurately"));
		est_row->Add(size_estimate_label, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
		est_row->Add(sample_estimate_btn, 0, wxALIGN_CENTER_VERTICAL);
		prog_box->Add(est_row, 0, wxLEFT | wxRIGHT | wxTOP | wxEXPAND, 6);

		audio_note_label = new wxStaticText(prog_parent, -1, wxEmptyString);
		audio_note_label->Hide();
		prog_box->Add(audio_note_label, 0, wxLEFT | wxRIGHT | wxTOP | wxEXPAND, 4);

		progress_gauge = new wxGauge(prog_parent, -1, 100, wxDefaultPosition, wxSize(-1, 18));
		prog_box->Add(progress_gauge, 0, wxLEFT | wxRIGHT | wxTOP | wxEXPAND, 6);

		status_label = new wxStaticText(prog_parent, -1, _("Ready."));
		prog_box->Add(status_label, 0, wxALL | wxEXPAND, 6);

		auto *log_pane = new wxCollapsiblePane(prog_parent, -1, _("FFmpeg log"));
		auto *log_pane_win = log_pane->GetPane();
		auto *log_sizer = new wxBoxSizer(wxVERTICAL);
		log_ctrl = new wxTextCtrl(log_pane_win, -1, wxEmptyString, wxDefaultPosition, wxSize(-1, 110),
			wxTE_MULTILINE | wxTE_READONLY | wxHSCROLL);
		log_sizer->Add(log_ctrl, 1, wxEXPAND);
		log_pane_win->SetSizer(log_sizer);
		prog_box->Add(log_pane, 1, wxLEFT | wxRIGHT | wxBOTTOM | wxEXPAND, 6);

		main_sizer->Add(prog_box, 1, wxLEFT | wxRIGHT | wxTOP | wxEXPAND, 8);

		// 5. Action buttons
		auto *btn_sizer = new wxBoxSizer(wxHORIZONTAL);
		open_folder_btn = new wxButton(this, -1, _("Open Output Folder"));
		open_folder_btn->Enable(false);
		start_btn = new wxButton(this, -1, _("Start Export"));
		start_btn->Enable(false);
		cancel_btn = new wxButton(this, -1, _("Cancel Export"));
		cancel_btn->Enable(false);
		close_btn = new wxButton(this, wxID_CLOSE, _("Close"));

		btn_sizer->Add(open_folder_btn, 0, wxRIGHT, 6);
		btn_sizer->AddStretchSpacer(1);
		btn_sizer->Add(start_btn, 0, wxRIGHT, 6);
		btn_sizer->Add(cancel_btn, 0, wxRIGHT, 6);
		btn_sizer->Add(close_btn, 0);

		main_sizer->Add(btn_sizer, 0, wxALL | wxEXPAND, 8);

		// Initial control states
		output_dir_ctrl->Enable(!same_dir_cb->GetValue());
		browse_dir_btn->Enable(!same_dir_cb->GetValue());
		SuggestOutputFilename();
		UpdateContainerDependentOptions();

		// Bind events
		browse_video_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
			wxFileDialog dlg(this, _("Select source video"), wxEmptyString, wxEmptyString,
				_("Video files (*.mp4;*.mkv;*.mov;*.webm;*.avi;*.ts;*.m2ts;*.flv;*.m4v;*.wmv;*.mpg;*.mpeg;*.vob;*.ogv)|*.mp4;*.mkv;*.mov;*.webm;*.avi;*.ts;*.m2ts;*.flv;*.m4v;*.wmv;*.mpg;*.mpeg;*.vob;*.ogv|All files (*.*)|*.*"),
				wxFD_OPEN | wxFD_FILE_MUST_EXIST);
			if (dlg.ShowModal() == wxID_OK) {
				video_path_ctrl->SetValue(dlg.GetPath());
				SuggestOutputFilename();
				StartProbeAsync();
			}
		});

		browse_fonts_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
			wxDirDialog dlg(this, _("Select fonts folder"), fonts_dir_ctrl->GetValue(), wxDD_DEFAULT_STYLE | wxDD_DIR_MUST_EXIST);
			if (dlg.ShowModal() == wxID_OK)
				fonts_dir_ctrl->SetValue(dlg.GetPath());
		});

		sub_current_radio->Bind(wxEVT_RADIOBUTTON, [this](wxCommandEvent &) {
			sub_path_ctrl->Enable(false);
			browse_sub_btn->Enable(false);
		});
		sub_external_radio->Bind(wxEVT_RADIOBUTTON, [this](wxCommandEvent &) {
			sub_path_ctrl->Enable(true);
			browse_sub_btn->Enable(true);
		});
		browse_sub_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
			wxFileDialog dlg(this, _("Select subtitle file"), wxEmptyString, wxEmptyString,
				_("Subtitle files (*.ass;*.ssa;*.srt)|*.ass;*.ssa;*.srt|All files (*.*)|*.*"),
				wxFD_OPEN | wxFD_FILE_MUST_EXIST);
			if (dlg.ShowModal() == wxID_OK)
				sub_path_ctrl->SetValue(dlg.GetPath());
		});

		same_dir_cb->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent &) {
			bool same = same_dir_cb->GetValue();
			output_dir_ctrl->Enable(!same);
			browse_dir_btn->Enable(!same);
		});

		browse_dir_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
			wxDirDialog dlg(this, _("Select output folder"), output_dir_ctrl->GetValue(), wxDD_DEFAULT_STYLE | wxDD_DIR_MUST_EXIST);
			if (dlg.ShowModal() == wxID_OK)
				output_dir_ctrl->SetValue(dlg.GetPath());
		});

		container_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) {
			SyncOutputExtension();
			RefreshEncoderDropdown();
			UpdateContainerDependentOptions();
			UpdateSizeEstimate();
		});

		color_mode_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) {
			RefreshEncoderDropdown();
			UpdateSizeEstimate();
		});
		codec_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) {
			RefreshEncoderDropdown();
			UpdateSizeEstimate();
		});
		encoder_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) {
			encoder_choice->SetToolTip(encoder_choice->GetStringSelection());
			if (!updating_controls) UpdateSizeEstimate();
		});
		preset_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) {
			UpdateSizeEstimate();
		});
		quality_slider->Bind(wxEVT_SLIDER, [this](wxCommandEvent &) {
			quality_spin->SetValue(quality_slider->GetValue());
			UpdateSizeEstimate();
		});
		quality_spin->Bind(wxEVT_SPINCTRL, [this](wxSpinEvent &) {
			quality_slider->SetValue(quality_spin->GetValue());
			UpdateSizeEstimate();
		});
		audio_mode_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent &) {
			UpdateSizeEstimate();
		});
		strip_metadata_cb->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent &) {
			UpdateContainerDependentOptions();
		});

		browse_ffmpeg_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
#ifdef _WIN32
			wxString filter = _("Executable files (*.exe)|*.exe|All files (*.*)|*.*");
#else
			wxString filter = _("All files (*)|*");
#endif
			wxFileDialog dlg(this, _("Select FFmpeg executable"), wxEmptyString, wxEmptyString, filter, wxFD_OPEN | wxFD_FILE_MUST_EXIST);
			if (dlg.ShowModal() == wxID_OK) {
				ffmpeg_path_ctrl->SetValue(dlg.GetPath());
				StartProbeAsync();
			}
		});

		log_pane->Bind(wxEVT_COLLAPSIBLEPANE_CHANGED, [this](wxCollapsiblePaneEvent &) {
			Layout();
			Fit();
		});

		start_btn->Bind(wxEVT_BUTTON, &DialogExportVideo::OnStartExport, this);
		sample_estimate_btn->Bind(wxEVT_BUTTON, &DialogExportVideo::OnSampleEstimate, this);
		cancel_btn->Bind(wxEVT_BUTTON, &DialogExportVideo::OnCancelExport, this);
		open_folder_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
			RevealFileInManager(last_completed_output);
		});
		close_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { Close(); });
		Bind(wxEVT_CLOSE_WINDOW, &DialogExportVideo::OnCloseWindow, this);

		SetSizerAndFit(main_sizer);
		wxSize best = GetSize();
		wxSize target(std::max(740, best.GetWidth()), best.GetHeight() + 18);
		SetMinSize(target);
		SetSize(target);
		CenterOnParent();

		StartProbeAsync();
	}

	~DialogExportVideo() override {
		destroyed.store(true);
		cancel_probe.store(true);
		cancel_export.store(true);
		if (probe_thread.joinable()) probe_thread.join();
		if (worker_thread.joinable()) worker_thread.join();
	}
};

} // namespace

void ShowExportVideoDialog(agi::Context *c) {
	DialogExportVideo dlg(c);
	dlg.ShowModal();
}
