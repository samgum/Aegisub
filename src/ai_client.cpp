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
size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
	auto out = static_cast<std::string *>(userdata);
	out->append(ptr, size * nmemb);
	return size * nmemb;
}

int curl_progress_cb(void *clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
	auto cancel = static_cast<std::atomic_bool const*>(clientp);
	return (cancel && cancel->load()) ? 1 : 0;
}

bool perform_http(std::string const& url, std::string const& api_key, std::string const* post_body,
                  long timeout_seconds, std::atomic_bool const* cancel_flag,
                  std::string& response_body, long& http_code, std::string& error) {
	CURL *curl = curl_easy_init();
	if (!curl) {
		error = "Failed to initialize libcurl.";
		return false;
	}

	curl_slist *headers = nullptr;
	headers = curl_slist_append(headers, "Accept: application/json");
	if (post_body)
		headers = curl_slist_append(headers, "Content-Type: application/json");
	if (!api_key.empty()) {
		std::string auth = "Authorization: Bearer " + api_key;
		headers = curl_slist_append(headers, auth.c_str());
	}

	response_body.clear();
	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
	if (post_body) {
		curl_easy_setopt(curl, CURLOPT_POST, 1L);
		curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_body->c_str());
		curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(post_body->size()));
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
#endif

} // namespace

std::vector<ProviderPreset> const& GetProviderPresets() {
	static const std::vector<ProviderPreset> presets = {
		{ "DeepSeek", "https://api.deepseek.com", "deepseek-chat", true },
		{ "OpenRouter", "https://openrouter.ai/api/v1", "deepseek/deepseek-chat-v3.1", true },
		{ "Gemini OpenAI-compatible", "https://generativelanguage.googleapis.com/v1beta/openai", "gemini-2.5-flash", true },
		{ "Alibaba Cloud Bailian", "https://dashscope.aliyuncs.com/compatible-mode/v1", "qwen3.5-plus", true },
		{ "OpenAI", "https://api.openai.com/v1", "gpt-5.2", true },
		{ "xAI Grok", "https://api.x.ai/v1", "grok-4-1-fast-non-reasoning", true },
		{ "Ollama (Local)", "http://127.0.0.1:11434/v1", "qwen2.5:14b", false },
		{ "LM Studio (Local)", "http://127.0.0.1:1234/v1", "local-model", false },
		{ "OpenAI-compatible custom", "https://api.openai.com/v1", "gpt-5.2", true }
	};
	return presets;
}

bool IsLocalEndpoint(std::string const& base_url) {
	std::string u = to_lower_copy(base_url);
	return u.find("://127.0.0.1") != std::string::npos
		|| u.find("://localhost") != std::string::npos
		|| u.find("://[::1]") != std::string::npos;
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
