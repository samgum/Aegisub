// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace agi::ai {

struct ProviderPreset {
	const char *name;
	const char *base_url;
	const char *model;
	bool requires_api_key;
};

enum class AudioEngineKind {
	Whisper = 0,
	Multimodal = 1,
	LocalAligner = 2
};

struct AudioTimingPreset {
	const char *name;
	const char *base_url;
	const char *model;
	AudioEngineKind engine;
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

struct TimedWord {
	int64_t start_ms = 0;
	int64_t end_ms = 0;
	std::string text;
};

struct TimedSegment {
	int64_t start_ms = 0;
	int64_t end_ms = 0;
	std::string text;
	std::vector<TimedWord> words;
};

struct WhisperTranscriptionRequest {
	std::string base_url;
	std::string api_key;
	std::string model;
	std::vector<uint8_t> wav_bytes;
	std::string filename = "chunk.wav";
	std::string language; // ISO-639-1 e.g. "zh", "en", "ja", or empty for auto
	std::string prompt;
	bool word_timestamps = false;
	long timeout_seconds = 300;
	std::atomic_bool const* cancel_flag = nullptr;
};

struct WhisperTranscriptionResponse {
	std::string full_text;
	std::vector<TimedSegment> segments;
	std::vector<TimedWord> words;
	std::string raw_body;
	long http_status = 0;
};

struct MultimodalAudioRequest {
	std::string base_url;
	std::string api_key;
	std::string model;
	std::string prompt;
	std::vector<uint8_t> wav_bytes;
	double temperature = 0.2;
	int max_tokens = 8192;
	long timeout_seconds = 300;
	std::atomic_bool const* cancel_flag = nullptr;
};

struct LocalAlignerRequest {
	std::string base_url;
	std::string transcript;
	std::vector<uint8_t> wav_bytes;
	std::string language;
	bool word_timing = false;
	long timeout_seconds = 300;
	std::atomic_bool const* cancel_flag = nullptr;
};

std::vector<ProviderPreset> const& GetProviderPresets();
std::vector<AudioTimingPreset> const& GetAudioTimingPresets();
bool IsLocalEndpoint(std::string const& base_url);
std::string SanitizeModelId(std::string model);

std::string GetSessionApiKey();
void SetSessionApiKey(std::string key);
std::string ResolveApiKey(std::string const& base_url, std::string const& explicit_key = {});
std::string NormalizeChatCompletionsUrl(std::string base_url);
std::string NormalizeModelsUrl(std::string base_url);
std::string NormalizeAudioTranscriptionsUrl(std::string base_url);

std::string Base64Encode(uint8_t const* data, size_t size);
std::string JsonEscape(std::string const& text);
std::string StripThinkBlocks(std::string const& text);
bool ExtractContentFromChatJson(std::string const& raw_json, std::string& content_out, std::string& reasoning_out);
bool ParseModelsListJson(std::string const& raw_json, std::vector<std::string>& models_out);
bool ParseWhisperVerboseJson(std::string const& raw_json, WhisperTranscriptionResponse& out);

bool ChatCompletion(ChatRequest const& req, ChatResponse& out, std::string& error);
bool TranscribeAudioWhisper(WhisperTranscriptionRequest const& req, WhisperTranscriptionResponse& out, std::string& error);
bool ChatCompletionWithAudio(MultimodalAudioRequest const& req, ChatResponse& out, std::string& error);
bool RunLocalForcedAligner(LocalAlignerRequest const& req, std::string& lrc_out, std::string& error);
bool FetchModels(std::string const& base_url, std::string const& api_key, std::vector<std::string>& models_out, std::string& error, long timeout_seconds = 20);
bool TestConnection(std::string const& base_url, std::string const& api_key, std::string const& model, std::string& info_out, std::string& error);

} // namespace agi::ai
