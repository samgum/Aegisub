// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#include "ai_client.h"

#include <libaegisub/cajun/elements.h>
#include <libaegisub/cajun/reader.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <locale>
#include <mutex>
#include <sstream>

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/trim.hpp>

#ifdef WITH_UPDATE_CHECKER
#include <curl/curl.h>
#endif

#ifdef _WIN32
#include <windows.h>
#endif

namespace agi::ai {
namespace {

std::mutex g_key_mutex;
std::string g_session_api_key;

std::string to_lower_copy(std::string s) {
	boost::algorithm::to_lower(s);
	return s;
}

std::string getenv_nonempty(char const* name) {
	if (!name) return {};
#ifdef _WIN32
	char *buf = nullptr;
	size_t len = 0;
	if (_dupenv_s(&buf, &len, name) == 0 && buf) {
		std::string val(buf);
		std::free(buf);
		boost::trim(val);
		return val;
	}
	return {};
#else
	const char *v = std::getenv(name);
	if (!v) return {};
	std::string val(v);
	boost::trim(val);
	return val;
#endif
}

bool is_reasoning_model_id(std::string const& model) {
	std::string m = to_lower_copy(model);
	if (m.find("deepseek-reasoner") != std::string::npos) return true;
	if (m.find("deepseek-r1") != std::string::npos) return true;
	if (m.rfind("o1", 0) == 0 || m.find("/o1") != std::string::npos) return true;
	if (m.rfind("o3", 0) == 0 || m.find("/o3") != std::string::npos) return true;
	if (m.rfind("o4", 0) == 0 || m.find("/o4") != std::string::npos) return true;
	return false;
}

bool is_qwen_thinking_capable(std::string const& base_url, std::string const& model) {
	std::string u = to_lower_copy(base_url);
	std::string m = to_lower_copy(model);
	return (u.find("dashscope") != std::string::npos || u.find("aliyuncs") != std::string::npos)
		&& (m.find("qwen3") != std::string::npos || m.find("qwq") != std::string::npos);
}

bool is_deepseek_endpoint(std::string const& base_url) {
	return to_lower_copy(base_url).find("deepseek") != std::string::npos;
}

struct CompatFlags {
	bool send_temperature = true;
	bool use_max_completion_tokens = false;
	bool send_max_tokens = true;
	bool send_reasoning_effort = false;
	bool send_deepseek_thinking = false;
	bool send_enable_thinking = false;
	bool send_json_mode = false;
};

std::string build_chat_body(ChatRequest const& req, CompatFlags const& flags) {
	std::ostringstream body;
	body.imbue(std::locale::classic());
	body << "{\"model\":\"" << JsonEscape(req.model) << "\",\"messages\":[";
	for (size_t i = 0; i < req.messages.size(); ++i) {
		if (i > 0) body << ',';
		body << "{\"role\":\"" << JsonEscape(req.messages[i].role)
		     << "\",\"content\":\"" << JsonEscape(req.messages[i].content) << "\"}";
	}
	body << "]";

	if (flags.send_temperature)
		body << ",\"temperature\":" << req.temperature;
	if (flags.send_max_tokens && req.max_tokens > 0) {
		if (flags.use_max_completion_tokens)
			body << ",\"max_completion_tokens\":" << req.max_tokens;
		else
			body << ",\"max_tokens\":" << req.max_tokens;
	}
	if (flags.send_json_mode)
		body << ",\"response_format\":{\"type\":\"json_object\"}";
	if (flags.send_reasoning_effort)
		body << ",\"reasoning_effort\":\"low\"";
	if (flags.send_deepseek_thinking)
		body << ",\"thinking\":{\"type\":\"enabled\"}";
	if (flags.send_enable_thinking)
		body << ",\"enable_thinking\":" << (req.thinking ? "true" : "false");

	body << "}";
	return body.str();
}

#ifdef WITH_UPDATE_CHECKER
#ifdef _WIN32
std::string detect_windows_system_proxy(std::string const& url) {
	if (!getenv_nonempty("HTTPS_PROXY").empty() || !getenv_nonempty("https_proxy").empty() ||
	    !getenv_nonempty("HTTP_PROXY").empty() || !getenv_nonempty("http_proxy").empty() ||
	    !getenv_nonempty("ALL_PROXY").empty() || !getenv_nonempty("all_proxy").empty())
		return {};
	if (IsLocalEndpoint(url))
		return {};

	HKEY hkey = nullptr;
	if (RegOpenKeyExA(HKEY_CURRENT_USER,
	                  "Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings",
	                  0, KEY_READ, &hkey) != ERROR_SUCCESS)
		return {};

	DWORD enabled = 0;
	DWORD enabled_sz = sizeof(enabled);
	bool proxy_on = RegQueryValueExA(hkey, "ProxyEnable", nullptr, nullptr,
	                                 reinterpret_cast<LPBYTE>(&enabled), &enabled_sz) == ERROR_SUCCESS
	                && enabled != 0;

	std::string proxy_server;
	if (proxy_on) {
		char buf[1024]{};
		DWORD buf_sz = sizeof(buf) - 1;
		if (RegQueryValueExA(hkey, "ProxyServer", nullptr, nullptr,
		                     reinterpret_cast<LPBYTE>(buf), &buf_sz) == ERROR_SUCCESS)
			proxy_server = buf;
	}
	RegCloseKey(hkey);
	boost::trim(proxy_server);
	if (proxy_server.empty()) return {};

	if (proxy_server.find('=') != std::string::npos) {
		bool is_https = url.rfind("https://", 0) == 0;
		std::string want = is_https ? "https=" : "http=";
		std::istringstream iss(proxy_server);
		std::string part, fallback;
		while (std::getline(iss, part, ';')) {
			boost::trim(part);
			if (part.rfind(want, 0) == 0)
				return "http://" + part.substr(want.size());
			if (part.rfind("socks=", 0) == 0 && fallback.empty())
				fallback = "socks5h://" + part.substr(6);
			else if (part.rfind("http=", 0) == 0 && fallback.empty())
				fallback = "http://" + part.substr(5);
		}
		return fallback;
	}
	if (proxy_server.find("://") == std::string::npos)
		return "http://" + proxy_server;
	return proxy_server;
}
#endif

size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
	auto out = static_cast<std::string *>(userdata);
	out->append(ptr, size * nmemb);
	return size * nmemb;
}

int curl_progress_cb(void *clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
	auto cancel = static_cast<std::atomic_bool const*>(clientp);
	return (cancel && cancel->load()) ? 1 : 0;
}

bool perform_http_custom(std::string const& url,
                         std::vector<std::string> const& extra_headers,
                         std::string const* post_body,
                         long timeout_seconds,
                         std::atomic_bool const* cancel_flag,
                         std::string& response_body,
                         long& http_code,
                         std::string& error) {
	CURL *curl = curl_easy_init();
	if (!curl) {
		error = "Failed to initialize libcurl.";
		return false;
	}

	curl_slist *headers = nullptr;
	for (auto const& h : extra_headers)
		headers = curl_slist_append(headers, h.c_str());

	response_body.clear();
	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
	if (post_body) {
		curl_easy_setopt(curl, CURLOPT_POST, 1L);
		curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_body->data());
		curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(post_body->size()));
	}
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_body);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds > 0 ? timeout_seconds : 120L);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
#ifdef _WIN32
	// Avoid Windows Schannel TLS 1.3 session-cache resumption failures on some HTTPS endpoints.
	curl_easy_setopt(curl, CURLOPT_SSL_SESSIONID_CACHE, 0L);
	std::string sys_proxy = detect_windows_system_proxy(url);
	if (!sys_proxy.empty())
		curl_easy_setopt(curl, CURLOPT_PROXY, sys_proxy.c_str());
#endif
	if (cancel_flag) {
		curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
		curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_progress_cb);
		curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::atomic_bool*>(cancel_flag));
	}

	CURLcode code = curl_easy_perform(curl);
	http_code = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
	curl_slist_free_all(headers);
	curl_easy_cleanup(curl);

	if (code == CURLE_ABORTED_BY_CALLBACK) {
		error = "Request cancelled by user.";
		return false;
	}
	if (code != CURLE_OK) {
		error = curl_easy_strerror(code);
		return false;
	}
	if (http_code < 200 || http_code >= 300) {
		error = "HTTP " + std::to_string(http_code) + ": " + response_body.substr(0, 1000);
		return false;
	}
	return true;
}

bool perform_http(std::string const& url, std::string const& api_key, std::string const* post_body,
                  long timeout_seconds, std::atomic_bool const* cancel_flag,
                  std::string& response_body, long& http_code, std::string& error) {
	std::vector<std::string> headers;
	headers.push_back("Accept: application/json");
	if (post_body)
		headers.push_back("Content-Type: application/json");
	if (!api_key.empty())
		headers.push_back("Authorization: Bearer " + api_key);
	return perform_http_custom(url, headers, post_body, timeout_seconds, cancel_flag, response_body, http_code, error);
}

void append_multipart_field(std::string& body, std::string const& boundary, std::string const& name, std::string const& value) {
	body += "--" + boundary + "\r\n";
	body += "Content-Disposition: form-data; name=\"" + name + "\"\r\n\r\n";
	body += value + "\r\n";
}

void append_multipart_file(std::string& body, std::string const& boundary, std::string const& name,
                           std::string const& filename, std::string const& content_type,
                           std::vector<uint8_t> const& bytes) {
	body += "--" + boundary + "\r\n";
	body += "Content-Disposition: form-data; name=\"" + name + "\"; filename=\"" + filename + "\"\r\n";
	body += "Content-Type: " + content_type + "\r\n\r\n";
	body.append(reinterpret_cast<char const*>(bytes.data()), bytes.size());
	body += "\r\n";
}

bool json_number_as_double(json::UnknownElement const& el, double& out) {
	try { out = static_cast<json::Double const&>(el); return true; } catch (...) {}
	try { out = static_cast<double>(static_cast<int64_t>(static_cast<json::Integer const&>(el))); return true; } catch (...) {}
	try { out = std::stod(static_cast<std::string const&>(static_cast<json::String const&>(el))); return true; } catch (...) {}
	return false;
}
#endif

bool is_gemini_native_endpoint(std::string const& base_url) {
	std::string u = to_lower_copy(base_url);
	return u.find("generativelanguage.googleapis.com") != std::string::npos
		&& u.find("/openai") == std::string::npos;
}

bool extract_gemini_native_content(std::string const& raw_json, std::string& content_out) {
	content_out.clear();
	try {
		std::istringstream iss(raw_json);
		json::UnknownElement root;
		json::Reader::Read(root, iss);
		auto const& obj = static_cast<json::Object const&>(root);
		auto cand_it = obj.find("candidates");
		if (cand_it == obj.end()) return false;
		auto const& cands = static_cast<json::Array const&>(cand_it->second);
		if (cands.empty()) return false;
		auto const& first = static_cast<json::Object const&>(cands[0]);
		auto cont_it = first.find("content");
		if (cont_it == first.end()) return false;
		auto const& cont = static_cast<json::Object const&>(cont_it->second);
		auto parts_it = cont.find("parts");
		if (parts_it == cont.end()) return false;
		auto const& parts = static_cast<json::Array const&>(parts_it->second);
		for (auto const& part : parts) {
			try {
				auto const& po = static_cast<json::Object const&>(part);
				auto t_it = po.find("text");
				if (t_it != po.end()) {
					if (!content_out.empty()) content_out += "\n";
					content_out += static_cast<json::String const&>(t_it->second);
				}
			} catch (...) {}
		}
		return !content_out.empty();
	} catch (...) {
		return false;
	}
}

} // namespace

std::vector<ProviderPreset> const& GetProviderPresets() {
	static const std::vector<ProviderPreset> presets = {
		{ "DeepSeek", "https://api.deepseek.com", "deepseek-flash", true },
		{ "DeepSeek Pro (V4)", "https://api.deepseek.com", "deepseek-v4-pro", true },
		{ "Google Gemini (OpenAI-compatible)", "https://generativelanguage.googleapis.com/v1beta/openai", "gemini-4-neon", true },
		{ "OpenRouter", "https://openrouter.ai/api/v1", "google/gemini-4-neon", true },
		{ "Alibaba Cloud Bailian (Qwen 3.8)", "https://dashscope.aliyuncs.com/compatible-mode/v1", "qwen3.8-max", true },
		{ "OpenAI", "https://api.openai.com/v1", "gpt-6.3-astra", true },
		{ "xAI Grok", "https://api.x.ai/v1", "grok-4.7", true },
		{ "Ollama (Local)", "http://127.0.0.1:11434/v1", "qwen3:14b", false },
		{ "LM Studio (Local)", "http://127.0.0.1:1234/v1", "local-model", false },
		{ "OpenAI-compatible custom", "https://api.openai.com/v1", "gpt-6.3-astra", true }
	};
	return presets;
}

std::vector<AudioTimingPreset> const& GetAudioTimingPresets() {
	static const std::vector<AudioTimingPreset> presets = {
		{ "Gemini Multimodal Audio (Gemini 4)", "https://generativelanguage.googleapis.com/v1beta", "gemini-4-neon", AudioEngineKind::Multimodal, true },
		{ "OpenRouter Multimodal Audio", "https://openrouter.ai/api/v1", "google/gemini-4-neon", AudioEngineKind::Multimodal, true },
		{ "OpenAI Audio Transcribe", "https://api.openai.com/v1", "gpt-transcribe", AudioEngineKind::Whisper, true },
		{ "Groq Whisper (Fast)", "https://api.groq.com/openai/v1", "whisper-large-v3-turbo", AudioEngineKind::Whisper, true },
		{ "Alibaba Cloud Bailian (Qwen Omni Audio)", "https://dashscope.aliyuncs.com/compatible-mode/v1", "qwen3-omni-flash", AudioEngineKind::Multimodal, true },
		{ "SiliconFlow ASR", "https://api.siliconflow.cn/v1", "FunAudioLLM/SenseVoiceSmall", AudioEngineKind::Whisper, true },
		{ "Local Whisper Server (whisper.cpp / faster-whisper)", "http://127.0.0.1:8000/v1", "whisper-1", AudioEngineKind::Whisper, false },
		{ "Local Forced Aligner (HTTP)", "http://127.0.0.1:17890", "local-aligner", AudioEngineKind::LocalAligner, false }
	};
	return presets;
}

bool IsLocalEndpoint(std::string const& base_url) {
	std::string u = to_lower_copy(base_url);
	return u.find("://127.0.0.1") != std::string::npos
		|| u.find("://localhost") != std::string::npos
		|| u.find("://[::1]") != std::string::npos;
}

std::string SanitizeModelId(std::string model) {
	boost::trim(model);
	std::string lower = to_lower_copy(model);
	// Migrate retired / sunsetting model IDs to their active replacements.
	if (lower == "deepseek-chat")
		return "deepseek-flash";
	if (lower == "deepseek-reasoner")
		return "deepseek-v4-pro";
	if (lower == "gemini-2.5-flash" || lower == "gemini-2.5-flash-preview" || lower == "gemini-4-argon")
		return "gemini-4-neon";
	if (lower == "gemini-2.5-pro")
		return "gemini-4-hydrogen";
	if (lower == "google/gemini-2.5-flash" || lower == "google/gemini-4-argon")
		return "google/gemini-4-neon";
	if (lower == "google/gemini-2.5-pro")
		return "google/gemini-4-hydrogen";
	return model;
}

std::string GetSessionApiKey() {
	std::lock_guard<std::mutex> lock(g_key_mutex);
	return g_session_api_key;
}

void SetSessionApiKey(std::string key) {
	boost::trim(key);
	std::lock_guard<std::mutex> lock(g_key_mutex);
	g_session_api_key = std::move(key);
}

std::string ResolveApiKey(std::string const& base_url, std::string const& explicit_key) {
	if (!explicit_key.empty())
		return explicit_key;
	{
		std::lock_guard<std::mutex> lock(g_key_mutex);
		if (!g_session_api_key.empty())
			return g_session_api_key;
	}
	if (auto v = getenv_nonempty("AEGISUB_AI_API_KEY"); !v.empty())
		return v;
	std::string u = to_lower_copy(base_url);
	if (u.find("deepseek") != std::string::npos) {
		if (auto v = getenv_nonempty("DEEPSEEK_API_KEY"); !v.empty()) return v;
	}
	else if (u.find("openrouter") != std::string::npos) {
		if (auto v = getenv_nonempty("OPENROUTER_API_KEY"); !v.empty()) return v;
	}
	else if (u.find("generativelanguage.googleapis.com") != std::string::npos) {
		if (auto v = getenv_nonempty("GEMINI_API_KEY"); !v.empty()) return v;
	}
	else if (u.find("dashscope") != std::string::npos || u.find("aliyuncs") != std::string::npos) {
		if (auto v = getenv_nonempty("DASHSCOPE_API_KEY"); !v.empty()) return v;
	}
	else if (u.find("api.x.ai") != std::string::npos) {
		if (auto v = getenv_nonempty("XAI_API_KEY"); !v.empty()) return v;
	}
	else if (u.find("groq.com") != std::string::npos) {
		if (auto v = getenv_nonempty("GROQ_API_KEY"); !v.empty()) return v;
	}
	else if (u.find("siliconflow") != std::string::npos) {
		if (auto v = getenv_nonempty("SILICONFLOW_API_KEY"); !v.empty()) return v;
	}
	else if (u.find("openai.com") != std::string::npos) {
		if (auto v = getenv_nonempty("OPENAI_API_KEY"); !v.empty()) return v;
	}
	return {};
}

std::string NormalizeChatCompletionsUrl(std::string base_url) {
	boost::trim(base_url);
	while (!base_url.empty() && base_url.back() == '/')
		base_url.pop_back();
	if (base_url.size() >= 17 && base_url.substr(base_url.size() - 17) == "/chat/completions")
		return base_url;
	return base_url + "/chat/completions";
}

std::string NormalizeModelsUrl(std::string base_url) {
	boost::trim(base_url);
	while (!base_url.empty() && base_url.back() == '/')
		base_url.pop_back();
	if (base_url.size() >= 17 && base_url.substr(base_url.size() - 17) == "/chat/completions")
		base_url.erase(base_url.size() - 17);
	if (base_url.size() >= 7 && base_url.substr(base_url.size() - 7) == "/models")
		return base_url;
	return base_url + "/models";
}

std::string NormalizeAudioTranscriptionsUrl(std::string base_url) {
	boost::trim(base_url);
	while (!base_url.empty() && base_url.back() == '/')
		base_url.pop_back();
	if (base_url.size() >= 21 && base_url.substr(base_url.size() - 21) == "/audio/transcriptions")
		return base_url;
	if (base_url.size() >= 17 && base_url.substr(base_url.size() - 17) == "/chat/completions")
		base_url.erase(base_url.size() - 17);
	if (base_url.size() >= 7 && base_url.substr(base_url.size() - 7) == "/models")
		base_url.erase(base_url.size() - 7);
	return base_url + "/audio/transcriptions";
}

std::string Base64Encode(uint8_t const* data, size_t size) {
	static constexpr char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	out.reserve(((size + 2) / 3) * 4);
	size_t i = 0;
	while (i + 2 < size) {
		uint32_t v = (static_cast<uint32_t>(data[i]) << 16)
			| (static_cast<uint32_t>(data[i + 1]) << 8)
			| static_cast<uint32_t>(data[i + 2]);
		out.push_back(kTable[(v >> 18) & 0x3F]);
		out.push_back(kTable[(v >> 12) & 0x3F]);
		out.push_back(kTable[(v >> 6) & 0x3F]);
		out.push_back(kTable[v & 0x3F]);
		i += 3;
	}
	if (i < size) {
		uint32_t v = static_cast<uint32_t>(data[i]) << 16;
		if (i + 1 < size) v |= static_cast<uint32_t>(data[i + 1]) << 8;
		out.push_back(kTable[(v >> 18) & 0x3F]);
		out.push_back(kTable[(v >> 12) & 0x3F]);
		out.push_back((i + 1 < size) ? kTable[(v >> 6) & 0x3F] : '=');
		out.push_back('=');
	}
	return out;
}

std::string JsonEscape(std::string const& text) {
	std::string out;
	out.reserve(text.size() + 16);
	for (char c : text) {
		switch (c) {
			case '\\': out += "\\\\"; break;
			case '"': out += "\\\""; break;
			case '\n': out += "\\n"; break;
			case '\r': out += "\\r"; break;
			case '\t': out += "\\t"; break;
			default:
				if (static_cast<unsigned char>(c) < 0x20) {
					char buf[7];
					std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned char>(c));
					out += buf;
				}
				else {
					out += c;
				}
		}
	}
	return out;
}

std::string StripThinkBlocks(std::string const& text) {
	std::string out;
	out.reserve(text.size());
	size_t pos = 0;
	while (pos < text.size()) {
		size_t open = text.find("<think>", pos);
		if (open == std::string::npos) {
			out.append(text, pos, std::string::npos);
			break;
		}
		out.append(text, pos, open - pos);
		size_t close = text.find("</think>", open + 7);
		if (close == std::string::npos)
			break;
		pos = close + 8;
	}
	boost::trim(out);
	return out;
}

bool ExtractContentFromChatJson(std::string const& raw_json, std::string& content_out, std::string& reasoning_out) {
	content_out.clear();
	reasoning_out.clear();
	try {
		std::istringstream iss(raw_json);
		json::UnknownElement root;
		json::Reader::Read(root, iss);
		auto const& obj = static_cast<json::Object const&>(root);
		auto choices_it = obj.find("choices");
		if (choices_it == obj.end()) return false;
		auto const& choices = static_cast<json::Array const&>(choices_it->second);
		if (choices.empty()) return false;
		auto const& first = static_cast<json::Object const&>(choices[0]);
		auto msg_it = first.find("message");
		if (msg_it == first.end()) return false;
		auto const& msg = static_cast<json::Object const&>(msg_it->second);

		auto rc_it = msg.find("reasoning_content");
		if (rc_it != msg.end()) {
			try { reasoning_out = static_cast<json::String const&>(rc_it->second); } catch (...) {}
		}

		auto content_it = msg.find("content");
		if (content_it != msg.end()) {
			try {
				content_out = static_cast<json::String const&>(content_it->second);
				return !content_out.empty();
			} catch (...) {
				// Some OpenAI-compatible gateways return content as an array of parts:
				// [{"type": "text", "text": "..."}]
				try {
					auto const& parts = static_cast<json::Array const&>(content_it->second);
					for (auto const& part : parts) {
						auto const& po = static_cast<json::Object const&>(part);
						auto txt_it = po.find("text");
						if (txt_it != po.end()) {
							try { content_out += static_cast<json::String const&>(txt_it->second); } catch (...) {}
						}
					}
					return !content_out.empty();
				} catch (...) {}
			}
		}
		return !reasoning_out.empty();
	} catch (...) {
		return false;
	}
}

bool ParseModelsListJson(std::string const& raw_json, std::vector<std::string>& models_out) {
	models_out.clear();
	try {
		std::istringstream iss(raw_json);
		json::UnknownElement root;
		json::Reader::Read(root, iss);
		auto const& obj = static_cast<json::Object const&>(root);
		auto data_it = obj.find("data");
		if (data_it == obj.end()) return false;
		auto const& data = static_cast<json::Array const&>(data_it->second);
		for (auto const& item : data) {
			try {
				auto const& mo = static_cast<json::Object const&>(item);
				auto id_it = mo.find("id");
				if (id_it != mo.end()) {
					std::string id = static_cast<json::String const&>(id_it->second);
					boost::trim(id);
					if (!id.empty())
						models_out.push_back(std::move(id));
				}
			} catch (...) {}
		}
		std::sort(models_out.begin(), models_out.end());
		models_out.erase(std::unique(models_out.begin(), models_out.end()), models_out.end());
		return !models_out.empty();
	} catch (...) {
		return false;
	}
}

bool ChatCompletion(ChatRequest const& req, ChatResponse& out, std::string& error) {
	out = ChatResponse{};
#ifndef WITH_UPDATE_CHECKER
	(void)req;
	error = "This build was compiled without libcurl support, so AI requests are unavailable.";
	return false;
#else
	if (req.base_url.empty()) {
		error = "AI Base URL is empty.";
		return false;
	}
	if (req.model.empty()) {
		error = "AI Model ID is empty.";
		return false;
	}
	std::string api_key = ResolveApiKey(req.base_url, req.api_key);
	if (api_key.empty() && !IsLocalEndpoint(req.base_url)) {
		error = "API key is required for remote endpoints. Enter your API key in AI Settings (or use a local endpoint like Ollama/LM Studio).";
		return false;
	}

	CompatFlags flags;
	if (is_reasoning_model_id(req.model)) {
		// Many reasoning models (OpenAI o-series, deepseek-reasoner) either ignore
		// or reject temperature; keep temperature omitted for OpenAI o-series.
		std::string m = to_lower_copy(req.model);
		if (m.rfind("o1", 0) == 0 || m.rfind("o3", 0) == 0 || m.rfind("o4", 0) == 0
			|| m.find("/o1") != std::string::npos || m.find("/o3") != std::string::npos || m.find("/o4") != std::string::npos) {
			flags.send_temperature = false;
			flags.use_max_completion_tokens = true;
		}
	}
	if (req.thinking) {
		flags.send_reasoning_effort = true;
		if (is_deepseek_endpoint(req.base_url))
			flags.send_deepseek_thinking = true;
	}
	if (is_qwen_thinking_capable(req.base_url, req.model))
		flags.send_enable_thinking = true;
	flags.send_json_mode = req.json_mode;

	std::string url = NormalizeChatCompletionsUrl(req.base_url);

	for (int attempt = 0; attempt < 3; ++attempt) {
		std::string body = build_chat_body(req, flags);
		std::string raw;
		long status = 0;
		std::string err;
		if (perform_http(url, api_key, &body, req.timeout_seconds, req.cancel_flag, raw, status, err)) {
			out.raw_body = raw;
			out.http_status = status;
			if (!ExtractContentFromChatJson(raw, out.content, out.reasoning)) {
				error = "Unexpected AI response format: " + raw.substr(0, 600);
				return false;
			}
			if (req.strip_thinking_tags)
				out.content = StripThinkBlocks(out.content);
			return true;
		}

		// Automatic parameter-compatibility fallback on HTTP 400/422.
		if ((status == 400 || status == 422) && attempt < 2) {
			std::string lower_err = to_lower_copy(err);
			bool adjusted = false;
			if (!flags.use_max_completion_tokens && lower_err.find("max_completion_tokens") != std::string::npos) {
				flags.use_max_completion_tokens = true;
				adjusted = true;
				out.compat_note += "switched to max_completion_tokens; ";
			}
			if (flags.send_temperature && lower_err.find("temperature") != std::string::npos) {
				flags.send_temperature = false;
				adjusted = true;
				out.compat_note += "omitted temperature; ";
			}
			if (flags.send_reasoning_effort && (lower_err.find("reasoning_effort") != std::string::npos || lower_err.find("reasoning") != std::string::npos)) {
				flags.send_reasoning_effort = false;
				adjusted = true;
				out.compat_note += "omitted reasoning_effort; ";
			}
			if (flags.send_deepseek_thinking && lower_err.find("thinking") != std::string::npos) {
				flags.send_deepseek_thinking = false;
				adjusted = true;
				out.compat_note += "omitted thinking; ";
			}
			if (flags.send_enable_thinking && lower_err.find("enable_thinking") != std::string::npos) {
				flags.send_enable_thinking = false;
				adjusted = true;
				out.compat_note += "omitted enable_thinking; ";
			}
			if (flags.send_json_mode && (lower_err.find("response_format") != std::string::npos || lower_err.find("json_object") != std::string::npos)) {
				flags.send_json_mode = false;
				adjusted = true;
				out.compat_note += "disabled response_format json_object; ";
			}
			if (!adjusted && (flags.send_reasoning_effort || flags.send_deepseek_thinking || flags.send_enable_thinking || flags.send_json_mode)) {
				// Broad safe retry: strip optional extension parameters.
				flags.send_reasoning_effort = false;
				flags.send_deepseek_thinking = false;
				flags.send_enable_thinking = false;
				flags.send_json_mode = false;
				adjusted = true;
				out.compat_note += "stripped optional params; ";
			}
			if (adjusted) {
				out.used_compat_fallback = true;
				continue;
			}
		}

		out.http_status = status;
		out.raw_body = raw;
		error = err;
		return false;
	}
	return false;
#endif
}

bool FetchModels(std::string const& base_url, std::string const& api_key, std::vector<std::string>& models_out, std::string& error, long timeout_seconds) {
	models_out.clear();
#ifndef WITH_UPDATE_CHECKER
	(void)base_url; (void)api_key; (void)timeout_seconds;
	error = "This build was compiled without libcurl support.";
	return false;
#else
	if (base_url.empty()) {
		error = "AI Base URL is empty.";
		return false;
	}
	std::string resolved_key = ResolveApiKey(base_url, api_key);
	if (resolved_key.empty() && !IsLocalEndpoint(base_url)) {
		error = "Enter an API key first (or use a local endpoint).";
		return false;
	}
	std::string url = NormalizeModelsUrl(base_url);
	std::string raw;
	long status = 0;
	if (!perform_http(url, resolved_key, nullptr, timeout_seconds, nullptr, raw, status, error))
		return false;
	if (!ParseModelsListJson(raw, models_out)) {
		error = "Endpoint returned no model IDs: " + raw.substr(0, 400);
		return false;
	}
	return true;
#endif
}

bool ParseWhisperVerboseJson(std::string const& raw_json, WhisperTranscriptionResponse& out) {
	out.full_text.clear();
	out.segments.clear();
	out.words.clear();
	try {
		std::istringstream iss(raw_json);
		json::UnknownElement root;
		json::Reader::Read(root, iss);
		auto const& obj = static_cast<json::Object const&>(root);

		auto text_it = obj.find("text");
		if (text_it != obj.end()) {
			try { out.full_text = static_cast<json::String const&>(text_it->second); } catch (...) {}
		}

		auto parse_word = [](json::Object const& wo, TimedWord& w) -> bool {
			auto wt = wo.find("word");
			if (wt == wo.end()) wt = wo.find("text");
			auto ws = wo.find("start");
			auto we = wo.find("end");
			if (wt == wo.end() || ws == wo.end() || we == wo.end()) return false;
			try {
				w.text = static_cast<json::String const&>(wt->second);
			} catch (...) { return false; }
			double s_sec = 0.0, e_sec = 0.0;
			try { s_sec = static_cast<json::Double const&>(ws->second); }
			catch (...) {
				try { s_sec = static_cast<double>(static_cast<int64_t>(static_cast<json::Integer const&>(ws->second))); }
				catch (...) { return false; }
			}
			try { e_sec = static_cast<json::Double const&>(we->second); }
			catch (...) {
				try { e_sec = static_cast<double>(static_cast<int64_t>(static_cast<json::Integer const&>(we->second))); }
				catch (...) { e_sec = s_sec + 0.1; }
			}
			w.start_ms = std::max<int64_t>(0, static_cast<int64_t>(s_sec * 1000.0 + 0.5));
			w.end_ms = std::max<int64_t>(w.start_ms, static_cast<int64_t>(e_sec * 1000.0 + 0.5));
			return !w.text.empty();
		};

		auto words_it = obj.find("words");
		if (words_it != obj.end()) {
			try {
				auto const& arr = static_cast<json::Array const&>(words_it->second);
				for (auto const& item : arr) {
					try {
						TimedWord w;
						if (parse_word(static_cast<json::Object const&>(item), w))
							out.words.push_back(std::move(w));
					} catch (...) {}
				}
			} catch (...) {}
		}

		auto segs_it = obj.find("segments");
		if (segs_it != obj.end()) {
			try {
				auto const& arr = static_cast<json::Array const&>(segs_it->second);
				for (auto const& item : arr) {
					try {
						auto const& so = static_cast<json::Object const&>(item);
						auto st_it = so.find("text");
						auto ss_it = so.find("start");
						auto se_it = so.find("end");
						if (st_it == so.end() || ss_it == so.end() || se_it == so.end()) continue;
						TimedSegment seg;
						seg.text = static_cast<json::String const&>(st_it->second);
						boost::trim(seg.text);
						double s_sec = 0.0, e_sec = 0.0;
						try { s_sec = static_cast<json::Double const&>(ss_it->second); }
						catch (...) { s_sec = static_cast<double>(static_cast<int64_t>(static_cast<json::Integer const&>(ss_it->second))); }
						try { e_sec = static_cast<json::Double const&>(se_it->second); }
						catch (...) { e_sec = static_cast<double>(static_cast<int64_t>(static_cast<json::Integer const&>(se_it->second))); }
						seg.start_ms = std::max<int64_t>(0, static_cast<int64_t>(s_sec * 1000.0 + 0.5));
						seg.end_ms = std::max<int64_t>(seg.start_ms + 100, static_cast<int64_t>(e_sec * 1000.0 + 0.5));
						auto sw_it = so.find("words");
						if (sw_it != so.end()) {
							try {
								auto const& warr = static_cast<json::Array const&>(sw_it->second);
								for (auto const& wi : warr) {
									TimedWord w;
									if (parse_word(static_cast<json::Object const&>(wi), w)) {
										seg.words.push_back(w);
										if (out.words.empty()) out.words.push_back(std::move(w));
									}
								}
							} catch (...) {}
						}
						if (!seg.text.empty())
							out.segments.push_back(std::move(seg));
					} catch (...) {}
				}
			} catch (...) {}
		}

		return !out.segments.empty() || !out.words.empty() || !out.full_text.empty();
	} catch (...) {
		return false;
	}
}

bool TranscribeAudioWhisper(WhisperTranscriptionRequest const& req, WhisperTranscriptionResponse& out, std::string& error) {
	out = WhisperTranscriptionResponse{};
#ifndef WITH_UPDATE_CHECKER
	(void)req;
	error = "This build was compiled without libcurl support, so AI audio requests are unavailable.";
	return false;
#else
	if (req.base_url.empty()) {
		error = "ASR Base URL is empty.";
		return false;
	}
	if (req.wav_bytes.empty()) {
		error = "Audio buffer is empty.";
		return false;
	}
	std::string api_key = ResolveApiKey(req.base_url, req.api_key);
	if (api_key.empty() && !IsLocalEndpoint(req.base_url)) {
		error = "API key is required for remote ASR endpoints.";
		return false;
	}

	std::string url = NormalizeAudioTranscriptionsUrl(req.base_url);
	std::string boundary = "----AegisubAudioBoundary9f4b2c1a";
	std::string body;
	body.reserve(req.wav_bytes.size() + 2048);

	append_multipart_file(body, boundary, "file", req.filename.empty() ? "chunk.wav" : req.filename, "audio/wav", req.wav_bytes);
	append_multipart_field(body, boundary, "model", req.model.empty() ? "whisper-1" : req.model);
	append_multipart_field(body, boundary, "response_format", "verbose_json");
	if (!req.language.empty())
		append_multipart_field(body, boundary, "language", req.language);
	if (!req.prompt.empty())
		append_multipart_field(body, boundary, "prompt", req.prompt);
	if (req.word_timestamps) {
		append_multipart_field(body, boundary, "timestamp_granularities[]", "word");
		append_multipart_field(body, boundary, "timestamp_granularities[]", "segment");
	}
	else {
		append_multipart_field(body, boundary, "timestamp_granularities[]", "segment");
	}
	body += "--" + boundary + "--\r\n";

	std::vector<std::string> headers;
	headers.push_back("Accept: application/json");
	headers.push_back("Content-Type: multipart/form-data; boundary=" + boundary);
	if (!api_key.empty())
		headers.push_back("Authorization: Bearer " + api_key);

	std::string raw;
	long status = 0;
	if (!perform_http_custom(url, headers, &body, req.timeout_seconds, req.cancel_flag, raw, status, error)) {
		// Retry once without timestamp_granularities[] for simpler Whisper-compatible gateways (e.g. SenseVoice / older whisper.cpp).
		if (status == 400 || status == 422) {
			std::string body2;
			body2.reserve(req.wav_bytes.size() + 1024);
			append_multipart_file(body2, boundary, "file", req.filename.empty() ? "chunk.wav" : req.filename, "audio/wav", req.wav_bytes);
			append_multipart_field(body2, boundary, "model", req.model.empty() ? "whisper-1" : req.model);
			append_multipart_field(body2, boundary, "response_format", "verbose_json");
			if (!req.language.empty())
				append_multipart_field(body2, boundary, "language", req.language);
			body2 += "--" + boundary + "--\r\n";
			std::string err2;
			if (!perform_http_custom(url, headers, &body2, req.timeout_seconds, req.cancel_flag, raw, status, err2)) {
				error = err2;
				out.http_status = status;
				out.raw_body = raw;
				return false;
			}
		}
		else {
			out.http_status = status;
			out.raw_body = raw;
			return false;
		}
	}

	out.http_status = status;
	out.raw_body = raw;
	if (!ParseWhisperVerboseJson(raw, out)) {
		error = "Unexpected ASR response format: " + raw.substr(0, 600);
		return false;
	}
	return true;
#endif
}

bool ChatCompletionWithAudio(MultimodalAudioRequest const& req, ChatResponse& out, std::string& error) {
	out = ChatResponse{};
#ifndef WITH_UPDATE_CHECKER
	(void)req;
	error = "This build was compiled without libcurl support, so multimodal audio requests are unavailable.";
	return false;
#else
	if (req.base_url.empty() || req.model.empty()) {
		error = "Audio AI Base URL or Model ID is empty.";
		return false;
	}
	if (req.wav_bytes.empty()) {
		error = "Audio buffer is empty.";
		return false;
	}
	std::string api_key = ResolveApiKey(req.base_url, req.api_key);
	if (api_key.empty() && !IsLocalEndpoint(req.base_url)) {
		error = "API key is required for remote multimodal audio endpoints.";
		return false;
	}

	std::string b64 = Base64Encode(req.wav_bytes.data(), req.wav_bytes.size());

	if (is_gemini_native_endpoint(req.base_url)) {
		std::string base = req.base_url;
		boost::trim(base);
		while (!base.empty() && base.back() == '/') base.pop_back();
		std::string model = req.model;
		if (model.rfind("models/", 0) == 0)
			model.erase(0, 7);
		std::string url = base + "/models/" + model + ":generateContent";

		std::ostringstream body;
		body.imbue(std::locale::classic());
		body << "{\"contents\":[{\"role\":\"user\",\"parts\":[{\"text\":\""
		     << JsonEscape(req.prompt)
		     << "\"},{\"inlineData\":{\"mimeType\":\"audio/wav\",\"data\":\""
		     << b64 << "\"}}]}],\"generationConfig\":{\"temperature\":"
		     << req.temperature;
		if (req.max_tokens > 0)
			body << ",\"maxOutputTokens\":" << req.max_tokens;
		body << "}}";

		std::vector<std::string> headers;
		headers.push_back("Accept: application/json");
		headers.push_back("Content-Type: application/json");
		if (!api_key.empty())
			headers.push_back("x-goog-api-key: " + api_key);

		std::string body_str = body.str();
		std::string raw;
		long status = 0;
		if (!perform_http_custom(url, headers, &body_str, req.timeout_seconds, req.cancel_flag, raw, status, error)) {
			out.http_status = status;
			out.raw_body = raw;
			return false;
		}
		out.http_status = status;
		out.raw_body = raw;
		if (!extract_gemini_native_content(raw, out.content)) {
			error = "Unexpected Gemini multimodal response: " + raw.substr(0, 600);
			return false;
		}
		out.content = StripThinkBlocks(out.content);
		return true;
	}

	// OpenAI / OpenRouter compatible multimodal chat completions with input_audio.
	std::string url = NormalizeChatCompletionsUrl(req.base_url);
	auto build_body = [&](bool send_temp, bool send_max) {
		std::ostringstream body;
		body.imbue(std::locale::classic());
		body << "{\"model\":\"" << JsonEscape(req.model)
		     << "\",\"messages\":[{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\""
		     << JsonEscape(req.prompt)
		     << "\"},{\"type\":\"input_audio\",\"input_audio\":{\"data\":\""
		     << b64 << "\",\"format\":\"wav\"}}]}]";
		if (send_temp) body << ",\"temperature\":" << req.temperature;
		if (send_max && req.max_tokens > 0) body << ",\"max_tokens\":" << req.max_tokens;
		body << "}";
		return body.str();
	};

	bool send_temp = true;
	bool send_max = true;
	for (int attempt = 0; attempt < 2; ++attempt) {
		std::string body_str = build_body(send_temp, send_max);
		std::string raw;
		long status = 0;
		std::string err;
		if (perform_http(url, api_key, &body_str, req.timeout_seconds, req.cancel_flag, raw, status, err)) {
			out.http_status = status;
			out.raw_body = raw;
			if (!ExtractContentFromChatJson(raw, out.content, out.reasoning)) {
				error = "Unexpected multimodal audio chat response: " + raw.substr(0, 600);
				return false;
			}
			out.content = StripThinkBlocks(out.content);
			return true;
		}
		if ((status == 400 || status == 422) && attempt == 0) {
			send_temp = false;
			send_max = false;
			out.used_compat_fallback = true;
			continue;
		}
		out.http_status = status;
		out.raw_body = raw;
		error = err;
		return false;
	}
	return false;
#endif
}

bool RunLocalForcedAligner(LocalAlignerRequest const& req, std::string& lrc_out, std::string& error) {
	lrc_out.clear();
#ifndef WITH_UPDATE_CHECKER
	(void)req;
	error = "This build was compiled without libcurl support.";
	return false;
#else
	std::string url = req.base_url;
	boost::trim(url);
	if (url.empty()) {
		error = "Local aligner URL is empty.";
		return false;
	}
	while (!url.empty() && url.back() == '/') url.pop_back();
	if (url.find("/align") == std::string::npos)
		url += "/align";

	std::string boundary = "----AegisubLocalAlignerBoundary7d3e1a";
	std::string body;
	body.reserve(req.wav_bytes.size() + req.transcript.size() + 1024);
	append_multipart_file(body, boundary, "audio", "chunk.wav", "audio/wav", req.wav_bytes);
	append_multipart_field(body, boundary, "transcript", req.transcript);
	append_multipart_field(body, boundary, "word_timing", req.word_timing ? "true" : "false");
	if (!req.language.empty())
		append_multipart_field(body, boundary, "language", req.language);
	body += "--" + boundary + "--\r\n";

	std::vector<std::string> headers;
	headers.push_back("Accept: application/json, text/plain");
	headers.push_back("Content-Type: multipart/form-data; boundary=" + boundary);

	std::string raw;
	long status = 0;
	if (!perform_http_custom(url, headers, &body, req.timeout_seconds, req.cancel_flag, raw, status, error))
		return false;

	boost::trim(raw);
	if (!raw.empty() && raw.front() == '{') {
		try {
			std::istringstream iss(raw);
			json::UnknownElement root;
			json::Reader::Read(root, iss);
			auto const& obj = static_cast<json::Object const&>(root);
			auto lrc_it = obj.find("lrc");
			if (lrc_it != obj.end()) {
				lrc_out = static_cast<json::String const&>(lrc_it->second);
				return !lrc_out.empty();
			}
			auto text_it = obj.find("text");
			if (text_it != obj.end()) {
				lrc_out = static_cast<json::String const&>(text_it->second);
				return !lrc_out.empty();
			}
		} catch (...) {}
	}
	lrc_out = raw;
	return !lrc_out.empty();
#endif
}

bool TestConnection(std::string const& base_url, std::string const& api_key, std::string const& model, std::string& info_out, std::string& error) {
	ChatRequest req;
	req.base_url = base_url;
	req.api_key = api_key;
	req.model = model;
	req.temperature = 0.0;
	req.max_tokens = 32;
	req.timeout_seconds = 30;
	req.strip_thinking_tags = true;
	req.messages = {
		{ "system", "Reply with OK only." },
		{ "user", "ping" }
	};
	ChatResponse resp;
	if (!ChatCompletion(req, resp, error))
		return false;
	info_out = "OK (HTTP " + std::to_string(resp.http_status) + ", reply: " + resp.content.substr(0, 80) + ")";
	if (resp.used_compat_fallback)
		info_out += " [auto-compat: " + resp.compat_note + "]";
	return true;
}

} // namespace agi::ai
