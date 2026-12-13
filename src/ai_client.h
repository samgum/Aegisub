// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#pragma once

#include <atomic>
#include <string>
#include <vector>

namespace agi::ai {

struct ProviderPreset {
	const char *name;
	const char *base_url;
	const char *model;
	bool requires_api_key;
};

struct ChatMessage {
	std::string role;
	std::string content;
};

struct ChatRequest {
	std::string base_url;
	std::string api_key;
	std::string model;
	std::vector<ChatMessage> messages;
	double temperature = 0.7;
	int max_tokens = 2048;
	bool thinking = false;
	bool json_mode = false;
	bool strip_thinking_tags = false;
	long timeout_seconds = 120;
	std::atomic_bool const* cancel_flag = nullptr;
};

struct ChatResponse {
	std::string content;
	std::string reasoning;
	std::string raw_body;
	long http_status = 0;
	bool used_compat_fallback = false;
	std::string compat_note;
};

std::vector<ProviderPreset> const& GetProviderPresets();
bool IsLocalEndpoint(std::string const& base_url);
std::string GetSessionApiKey();
void SetSessionApiKey(std::string key);
std::string ResolveApiKey(std::string const& base_url, std::string const& explicit_key = {});
std::string NormalizeChatCompletionsUrl(std::string base_url);
std::string NormalizeModelsUrl(std::string base_url);

std::string JsonEscape(std::string const& text);
std::string StripThinkBlocks(std::string const& text);
bool ExtractContentFromChatJson(std::string const& raw_json, std::string& content_out, std::string& reasoning_out);
bool ParseModelsListJson(std::string const& raw_json, std::vector<std::string>& models_out);

bool ChatCompletion(ChatRequest const& req, ChatResponse& out, std::string& error);
bool FetchModels(std::string const& base_url, std::string const& api_key, std::vector<std::string>& models_out, std::string& error, long timeout_seconds = 20);
bool TestConnection(std::string const& base_url, std::string const& api_key, std::string const& model, std::string& info_out, std::string& error);

} // namespace agi::ai
