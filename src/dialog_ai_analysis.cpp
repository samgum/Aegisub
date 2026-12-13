// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#include "ai_client.h"
#include "ass_dialogue.h"
#include "compat.h"
#include "dialogs.h"
#include "format.h"
#include "include/aegisub/context.h"
#include "options.h"
#include "selection_controller.h"
#include "utils.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <locale>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <wx/app.h>
#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/clipbrd.h>
#include <wx/combobox.h>
#include <wx/dataobj.h>
#include <wx/dialog.h>
#include <wx/msgdlg.h>
#include <wx/sizer.h>
#include <wx/spinctrl.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/utils.h>

#ifdef WITH_UPDATE_CHECKER
#include <curl/curl.h>
#endif

namespace {
std::string session_api_key;
std::map<std::string, std::string> response_cache;
std::mutex response_cache_mutex;

struct ProviderPreset {
	const char *name;
	const char *base_url;
	const char *model;
};

ProviderPreset const provider_presets[] = {
	{ "DeepSeek (V4.1 Flash)", "https://api.deepseek.com", "deepseek-flash" },
	{ "DeepSeek (V4 Pro)", "https://api.deepseek.com", "deepseek-v4-pro" },
	{ "Google Gemini (OpenAI-compatible)", "https://generativelanguage.googleapis.com/v1beta/openai", "gemini-4-hydrogen" },
	{ "OpenRouter", "https://openrouter.ai/api/v1", "google/gemini-4-hydrogen" },
	{ "Alibaba Cloud Bailian (Qwen 3.8)", "https://dashscope.aliyuncs.com/compatible-mode/v1", "qwen3.8-max" },
	{ "OpenAI", "https://api.openai.com/v1", "gpt-5.5" },
	{ "xAI Grok", "https://api.x.ai/v1", "grok-4.7" },
	{ "Ollama (Local)", "http://127.0.0.1:11434/v1", "qwen3:14b" },
	{ "LM Studio (Local)", "http://127.0.0.1:1234/v1", "local-model" },
	{ "OpenAI-compatible custom", "https://api.openai.com/v1", "gpt-5.5" }
};

std::string json_escape_ai(std::string const& text) {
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

std::string json_unescape_ai(std::string const& text) {
	auto append_utf8 = [](std::string& out, uint32_t cp) {
		if (cp < 0x80) {
			out += static_cast<char>(cp);
		}
		else if (cp < 0x800) {
			out += static_cast<char>(0xC0 | (cp >> 6));
			out += static_cast<char>(0x80 | (cp & 0x3F));
		}
		else if (cp < 0x10000) {
			out += static_cast<char>(0xE0 | (cp >> 12));
			out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
			out += static_cast<char>(0x80 | (cp & 0x3F));
		}
		else {
			out += static_cast<char>(0xF0 | (cp >> 18));
			out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
			out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
			out += static_cast<char>(0x80 | (cp & 0x3F));
		}
	};
	auto parse_hex4 = [&](size_t offset, uint32_t& val) {
		if (offset + 4 > text.size())
			return false;
		val = 0;
		for (size_t k = 0; k < 4; ++k) {
			unsigned char h = static_cast<unsigned char>(text[offset + k]);
			val <<= 4;
			if (h >= '0' && h <= '9') val |= (h - '0');
			else if (h >= 'a' && h <= 'f') val |= (h - 'a' + 10);
			else if (h >= 'A' && h <= 'F') val |= (h - 'A' + 10);
			else return false;
		}
		return true;
	};

	std::string out;
	out.reserve(text.size());
	for (size_t i = 0; i < text.size(); ++i) {
		if (text[i] != '\\' || i + 1 >= text.size()) {
			out += text[i];
			continue;
		}
		char c = text[++i];
		switch (c) {
			case 'n': out += '\n'; break;
			case 'r': out += '\r'; break;
			case 't': out += '\t'; break;
			case 'b': out += '\b'; break;
			case 'f': out += '\f'; break;
			case '/': out += '/'; break;
			case '"': out += '"'; break;
			case '\\': out += '\\'; break;
			case 'u': {
				uint32_t cp = 0;
				if (parse_hex4(i + 1, cp)) {
					i += 4;
					if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 < text.size()
					&& text[i + 1] == '\\' && text[i + 2] == 'u') {
						uint32_t low = 0;
						if (parse_hex4(i + 3, low) && low >= 0xDC00 && low <= 0xDFFF) {
							cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
							i += 6;
						}
					}
					append_utf8(out, cp);
				}
				else {
					out += 'u';
				}
				break;
			}
			default: out += c; break;
		}
	}
	return out;
}

std::string extract_message_content(std::string const& json) {
	size_t search_pos = 0;
	while (true) {
		size_t key = json.find("\"content\"", search_pos);
		if (key == std::string::npos)
			return {};
		size_t colon = json.find(':', key + 9);
		if (colon == std::string::npos)
			return {};
		size_t val = colon + 1;
		while (val < json.size() && std::isspace(static_cast<unsigned char>(json[val])))
			++val;
		if (val >= json.size())
			return {};
		if (json[val] != '"') {
			search_pos = val;
			continue;
		}

		std::string raw;
		bool escaped = false;
		for (size_t i = val + 1; i < json.size(); ++i) {
			char c = json[i];
			if (escaped) {
				raw += '\\';
				raw += c;
				escaped = false;
				continue;
			}
			if (c == '\\') {
				escaped = true;
				continue;
			}
			if (c == '"') {
				std::string parsed = json_unescape_ai(raw);
				if (!parsed.empty())
					return parsed;
				search_pos = i + 1;
				break;
			}
			raw += c;
		}
		if (search_pos <= val)
			return {};
	}
}

std::string default_target_language() {
	std::string lang = OPT_GET("App/Language")->GetString();
	std::transform(lang.begin(), lang.end(), lang.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	if (lang.find("zh") == 0)
		return "Chinese";
	if (lang.find("ja") == 0)
		return "Japanese";
	if (lang.find("ko") == 0)
		return "Korean";
	if (lang.find("fr") == 0)
		return "French";
	if (lang.find("de") == 0)
		return "German";
	if (lang.find("es") == 0)
		return "Spanish";
	return "English";
}

std::string chat_completions_url(std::string base_url) {
	while (!base_url.empty() && base_url.back() == '/')
		base_url.pop_back();
	if (base_url.size() >= 17 && base_url.substr(base_url.size() - 17) == "/chat/completions")
		return base_url;
	return base_url + "/chat/completions";
}

#ifdef WITH_UPDATE_CHECKER
size_t write_response(char *ptr, size_t size, size_t nmemb, void *userdata) {
	auto out = static_cast<std::string *>(userdata);
	out->append(ptr, size * nmemb);
	return size * nmemb;
}

bool call_ai(std::string const& body, std::string const& base_url, std::string const& api_key, std::string& response, std::string& error) {
	CURL *curl = curl_easy_init();
	if (!curl) {
		error = "Failed to initialize libcurl.";
		return false;
	}

	curl_slist *headers = nullptr;
	headers = curl_slist_append(headers, "Content-Type: application/json");
	if (!api_key.empty()) {
		std::string auth = "Authorization: Bearer " + api_key;
		headers = curl_slist_append(headers, auth.c_str());
	}
	headers = curl_slist_append(headers, "Accept: application/json");

	std::string url = chat_completions_url(base_url);
	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
	curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_response);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
#ifdef _WIN32
	curl_easy_setopt(curl, CURLOPT_SSL_SESSIONID_CACHE, 0L);
#endif

	CURLcode code = curl_easy_perform(curl);
	long http_code = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
	curl_slist_free_all(headers);
	curl_easy_cleanup(curl);

	if (code != CURLE_OK) {
		error = curl_easy_strerror(code);
		return false;
	}
	if (http_code < 200 || http_code >= 300) {
		error = "HTTP " + std::to_string(http_code) + ": " + response.substr(0, 1000);
		return false;
	}
	return true;
}
#endif

class DialogAIAnalysisSettings final : public wxDialog {
	wxCheckBox *enabled;
	wxChoice *provider;
	wxTextCtrl *base_url;
	wxComboBox *model;
	wxButton *fetch_models_btn;
	wxButton *test_conn_btn;
	wxStaticText *status_text;
	wxTextCtrl *api_key;
	wxTextCtrl *target_language;
	wxTextCtrl *temperature;
	wxSpinCtrl *max_tokens;
	wxCheckBox *thinking;
	wxCheckBox *cache;
	std::shared_ptr<std::atomic_bool> alive = std::make_shared<std::atomic_bool>(true);

	void OnProvider(wxCommandEvent&) {
		int sel = provider->GetSelection();
		if (sel >= 0 && sel < static_cast<int>(sizeof(provider_presets) / sizeof(provider_presets[0]))) {
			base_url->ChangeValue(provider_presets[sel].base_url);
			model->SetValue(provider_presets[sel].model);
		}
	}

	void OnFetchModels(wxCommandEvent&) {
		std::string url = from_wx(base_url->GetValue());
		std::string key = from_wx(api_key->GetValue());
		fetch_models_btn->Enable(false);
		status_text->SetLabel(_("Fetching models from endpoint..."));
		auto alive_token = alive;
		std::thread([this, alive_token, url, key] {
			std::vector<std::string> models;
			std::string err;
			bool ok = agi::ai::FetchModels(url, key, models, err);
			if (alive_token->load() && wxTheApp) {
				wxTheApp->CallAfter([this, alive_token, ok, models = std::move(models), err = std::move(err)] {
					if (!alive_token->load()) return;
					fetch_models_btn->Enable(true);
					if (!ok) {
						status_text->SetLabel(fmt_tl("Fetch models failed: %s", err.substr(0, 140)));
						return;
					}
					wxString current = model->GetValue();
					model->Clear();
					for (auto const& m : models)
						model->Append(to_wx(m));
					if (!current.empty())
						model->SetValue(current);
					else if (!models.empty())
						model->SetValue(to_wx(models.front()));
					status_text->SetLabel(wxString::Format(_("Loaded %zu models from endpoint."), models.size()));
				});
			}
		}).detach();
	}

	void OnTestConnection(wxCommandEvent&) {
		std::string url = from_wx(base_url->GetValue());
		std::string key = from_wx(api_key->GetValue());
		std::string mdl = from_wx(model->GetValue());
		test_conn_btn->Enable(false);
		status_text->SetLabel(_("Testing model connection..."));
		auto alive_token = alive;
		std::thread([this, alive_token, url, key, mdl] {
			std::string info, err;
			bool ok = agi::ai::TestConnection(url, key, mdl, info, err);
			if (alive_token->load() && wxTheApp) {
				wxTheApp->CallAfter([this, alive_token, ok, info = std::move(info), err = std::move(err)] {
					if (!alive_token->load()) return;
					test_conn_btn->Enable(true);
					if (ok)
						status_text->SetLabel(to_wx(info));
					else
						status_text->SetLabel(fmt_tl("Test failed: %s", err.substr(0, 160)));
				});
			}
		}).detach();
	}

	void OnOK(wxCommandEvent&) {
		if (thinking->GetValue()) {
			wxMessageBox(_("Only enable thinking when you know the selected model supports reasoning parameters. Unsupported models may reject the request."), _("AI Grammar Analysis Settings"), wxICON_INFORMATION);
		}
		session_api_key = from_wx(api_key->GetValue());
		agi::ai::SetSessionApiKey(session_api_key);
		OPT_SET("Tool/AI Analysis/Enabled")->SetBool(enabled->GetValue());
		OPT_SET("Tool/AI Analysis/Provider")->SetInt(provider->GetSelection());
		OPT_SET("Tool/AI Analysis/Base URL")->SetString(from_wx(base_url->GetValue()));
		OPT_SET("Tool/AI Analysis/Model")->SetString(from_wx(model->GetValue()));
		OPT_SET("Tool/AI Analysis/Target Language")->SetString(from_wx(target_language->GetValue()));
		OPT_SET("Tool/AI Analysis/Temperature")->SetDouble(std::max(0.0, std::min(2.0, wxAtof(temperature->GetValue()))));
		OPT_SET("Tool/AI Analysis/Max Tokens")->SetInt(max_tokens->GetValue());
		OPT_SET("Tool/AI Analysis/Thinking")->SetBool(thinking->GetValue());
		OPT_SET("Tool/AI Analysis/Cache")->SetBool(cache->GetValue());
		EndModal(wxID_OK);
	}

public:
	~DialogAIAnalysisSettings() {
		alive->store(false);
	}

	DialogAIAnalysisSettings(wxWindow *parent)
	: wxDialog(parent, -1, _("AI Model & Analysis Settings"))
	{
		if (session_api_key.empty())
			session_api_key = agi::ai::GetSessionApiKey();

		enabled = new wxCheckBox(this, -1, _("Enable AI button beside the subtitle text box"));
		enabled->SetValue(OPT_GET("Tool/AI Analysis/Enabled")->GetBool());

		wxArrayString providers;
		for (auto const& preset : provider_presets)
			providers.push_back(preset.name);
		provider = new wxChoice(this, -1, wxDefaultPosition, wxDefaultSize, providers);
		int provider_selection = static_cast<int>(OPT_GET("Tool/AI Analysis/Provider")->GetInt());
		provider->SetSelection(std::max(0, std::min(provider_selection, static_cast<int>(providers.size()) - 1)));

		base_url = new wxTextCtrl(this, -1, to_wx(OPT_GET("Tool/AI Analysis/Base URL")->GetString()));
		wxArrayString model_choices;
		std::string raw_saved_model = OPT_GET("Tool/AI Analysis/Model")->GetString();
		std::string saved_model = agi::ai::SanitizeModelId(raw_saved_model);
		if (saved_model != raw_saved_model && !saved_model.empty())
			OPT_SET("Tool/AI Analysis/Model")->SetString(saved_model);
		if (!saved_model.empty()) model_choices.push_back(to_wx(saved_model));
		for (auto const& preset : provider_presets) {
			if (model_choices.Index(to_wx(preset.model)) == wxNOT_FOUND)
				model_choices.push_back(to_wx(preset.model));
		}
		for (char const* extra_m : {
			"gemini-4-neon", "gemini-4-carbon", "gemini-4-argon", "gemini-3.8-flash", "gemini-3.5-flash-lite",
			"google/gemini-4-neon", "google/gemini-4-carbon", "google/gemini-4-argon", "google/gemini-3.8-flash",
			"deepseek/deepseek-v4-pro", "deepseek/deepseek-flash",
			"qwen3.8-flash", "gpt-5.5-pro", "gpt-6-luna"
		}) {
			if (model_choices.Index(to_wx(extra_m)) == wxNOT_FOUND)
				model_choices.push_back(to_wx(extra_m));
		}
		model = new wxComboBox(this, -1, to_wx(saved_model), wxDefaultPosition, wxDefaultSize, model_choices, wxCB_DROPDOWN);
		fetch_models_btn = new wxButton(this, -1, _("Fetch Models"));
		test_conn_btn = new wxButton(this, -1, _("Test"));
		auto model_row = new wxBoxSizer(wxHORIZONTAL);
		model_row->Add(model, wxSizerFlags(1).Expand().Border(wxRIGHT, 4));
		model_row->Add(fetch_models_btn, wxSizerFlags(0).Center().Border(wxRIGHT, 4));
		model_row->Add(test_conn_btn, wxSizerFlags(0).Center());

		api_key = new wxTextCtrl(this, -1, to_wx(session_api_key), wxDefaultPosition, wxDefaultSize, wxTE_PASSWORD);
		api_key->SetHint(_("Optional for local endpoints (Ollama / LM Studio); or set AEGISUB_AI_API_KEY"));
		target_language = new wxTextCtrl(this, -1, to_wx(OPT_GET("Tool/AI Analysis/Target Language")->GetString().empty() ? default_target_language() : OPT_GET("Tool/AI Analysis/Target Language")->GetString()));
		temperature = new wxTextCtrl(this, -1, wxString::Format("%.2f", OPT_GET("Tool/AI Analysis/Temperature")->GetDouble()));
		max_tokens = new wxSpinCtrl(this, -1, "", wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, 128, 32000, OPT_GET("Tool/AI Analysis/Max Tokens")->GetInt());
		thinking = new wxCheckBox(this, -1, _("Enable thinking/reasoning parameters"));
		thinking->SetValue(OPT_GET("Tool/AI Analysis/Thinking")->GetBool());
		cache = new wxCheckBox(this, -1, _("Cache identical analysis results in this session"));
		cache->SetValue(OPT_GET("Tool/AI Analysis/Cache")->GetBool());
		status_text = new wxStaticText(this, -1, _("Shared by AI Grammar Analysis, AI Translation, and AI Review. Incompatible model parameters auto-fallback."));

		auto grid = new wxFlexGridSizer(2, 8, 6);
		grid->AddGrowableCol(1, 1);
		grid->Add(new wxStaticText(this, -1, _("Provider preset")), wxSizerFlags().Center().Right());
		grid->Add(provider, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Base URL")), wxSizerFlags().Center().Right());
		grid->Add(base_url, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Model")), wxSizerFlags().Center().Right());
		grid->Add(model_row, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("API key (kept in memory only)")), wxSizerFlags().Center().Right());
		grid->Add(api_key, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Default target language")), wxSizerFlags().Center().Right());
		grid->Add(target_language, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Temperature")), wxSizerFlags().Center().Right());
		grid->Add(temperature, wxSizerFlags(1).Expand());
		grid->Add(new wxStaticText(this, -1, _("Max tokens")), wxSizerFlags().Center().Right());
		grid->Add(max_tokens, wxSizerFlags(1).Expand());

		auto main = new wxBoxSizer(wxVERTICAL);
		main->Add(enabled, wxSizerFlags().Expand().Border());
		main->Add(grid, wxSizerFlags(1).Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		main->Add(thinking, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		main->Add(cache, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		main->Add(status_text, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		main->Add(CreateButtonSizer(wxOK | wxCANCEL), wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		SetSizerAndFit(main);
		SetMinSize(FromDIP(wxSize(680, -1)));
		CenterOnParent();

		provider->Bind(wxEVT_CHOICE, &DialogAIAnalysisSettings::OnProvider, this);
		fetch_models_btn->Bind(wxEVT_BUTTON, &DialogAIAnalysisSettings::OnFetchModels, this);
		test_conn_btn->Bind(wxEVT_BUTTON, &DialogAIAnalysisSettings::OnTestConnection, this);
		Bind(wxEVT_BUTTON, &DialogAIAnalysisSettings::OnOK, this, wxID_OK);
	}
};

class DialogAIAnalysis final : public wxDialog {
	std::string text;
	wxTextCtrl *target_language;
	wxTextCtrl *result;
	wxButton *analyze_button = nullptr;
	std::shared_ptr<std::atomic_bool> alive = std::make_shared<std::atomic_bool>(true);

	void Analyze(wxCommandEvent&) {
		if (!OPT_GET("Tool/AI Analysis/Enabled")->GetBool()) {
			DialogAIAnalysisSettings(this).ShowModal();
			if (!OPT_GET("Tool/AI Analysis/Enabled")->GetBool())
				return;
		}
		std::string base_url = OPT_GET("Tool/AI Analysis/Base URL")->GetString();
		std::string resolved_key = agi::ai::ResolveApiKey(base_url, session_api_key);
		if (resolved_key.empty() && !agi::ai::IsLocalEndpoint(base_url)) {
			DialogAIAnalysisSettings(this).ShowModal();
			base_url = OPT_GET("Tool/AI Analysis/Base URL")->GetString();
			resolved_key = agi::ai::ResolveApiKey(base_url, session_api_key);
			if (resolved_key.empty() && !agi::ai::IsLocalEndpoint(base_url))
				return;
		}

		std::string raw_model = OPT_GET("Tool/AI Analysis/Model")->GetString();
		std::string model = agi::ai::SanitizeModelId(raw_model);
		if (model != raw_model && !model.empty())
			OPT_SET("Tool/AI Analysis/Model")->SetString(model);
		std::string target = from_wx(target_language->GetValue());
		double temp = OPT_GET("Tool/AI Analysis/Temperature")->GetDouble();
		int max_tokens = OPT_GET("Tool/AI Analysis/Max Tokens")->GetInt();
		bool thinking = OPT_GET("Tool/AI Analysis/Thinking")->GetBool();

		std::string cache_key = base_url + "\n" + model + "\n" + target + "\n" + text + "\n" + (thinking ? "1" : "0");
		if (OPT_GET("Tool/AI Analysis/Cache")->GetBool()) {
			std::lock_guard<std::mutex> lock(response_cache_mutex);
			auto it = response_cache.find(cache_key);
			if (it != response_cache.end()) {
				result->SetValue(to_wx(it->second));
				return;
			}
		}

		std::string system = "You are a professional subtitle grammar and translation assistant. Analyze only the provided subtitle line. Ignore ASS override tags if any are present. Write every heading and every explanation in the requested target language. Be complete but practical for subtitle editing: include source meaning, grammar structure, word/phrase notes, particles or function words when relevant, nuance and tone, subtitle-localization notes, recommended translation, and optional alternatives.";
		std::string user = "Target language for the entire analysis and translation: " + target + "\nSubtitle text:\n" + text;
		std::ostringstream body;
		body.imbue(std::locale::classic());
		body << "{\"model\":\"" << json_escape_ai(model) << "\",\"messages\":["
			<< "{\"role\":\"system\",\"content\":\"" << json_escape_ai(system) << "\"},"
			<< "{\"role\":\"user\",\"content\":\"" << json_escape_ai(user) << "\"}],"
			<< "\"temperature\":" << temp << ",\"max_tokens\":" << max_tokens;
		if (thinking)
			body << ",\"reasoning_effort\":\"low\"";
		if (thinking && base_url.find("deepseek") != std::string::npos)
			body << ",\"thinking\":{\"type\":\"enabled\"}";
		body << "}";
		std::string request_body = body.str();

#ifdef WITH_UPDATE_CHECKER
		result->SetValue(_("Analyzing..."));
		if (analyze_button)
			analyze_button->Enable(false);
		auto alive_token = alive;
		std::string api_key = resolved_key;
		bool cache_enabled = OPT_GET("Tool/AI Analysis/Cache")->GetBool();
		wxTextCtrl *result_ctrl = result;
		wxButton *button = analyze_button;
		std::thread([alive_token, result_ctrl, button, cache_key, request_body, base_url, api_key, cache_enabled] {
			std::string raw_response;
			std::string error;
			bool ok = call_ai(request_body, base_url, api_key, raw_response, error);
			std::string content;
			if (ok) {
				std::string reasoning;
				if (!agi::ai::ExtractContentFromChatJson(raw_response, content, reasoning))
					content = extract_message_content(raw_response);
				if (content.empty())
					content = raw_response;
				if (cache_enabled) {
					std::lock_guard<std::mutex> lock(response_cache_mutex);
					response_cache[cache_key] = content;
				}
			}
			else {
				content = error;
			}

			if (alive_token->load() && wxTheApp) {
				wxTheApp->CallAfter([alive_token, result_ctrl, button, content] {
					if (!alive_token->load())
						return;
					result_ctrl->SetValue(to_wx(content));
					if (button)
						button->Enable(true);
				});
			}
		}).detach();
#else
		result->SetValue(_("This build was compiled without libcurl/update-checker support, so AI requests are unavailable."));
#endif
	}

	void CopyAll(wxCommandEvent&) {
		if (wxTheClipboard->Open()) {
			wxTheClipboard->SetData(new wxTextDataObject(result->GetValue()));
			wxTheClipboard->Close();
		}
	}

public:
	~DialogAIAnalysis() {
		alive->store(false);
	}

	DialogAIAnalysis(wxWindow *parent, std::string line_text)
	: wxDialog(parent, -1, _("AI Grammar Analysis"), wxDefaultPosition, parent ? parent->FromDIP(wxSize(720, 560)) : wxSize(720, 560), wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
	, text(std::move(line_text))
	{
		wxString target = to_wx(OPT_GET("Tool/AI Analysis/Target Language")->GetString().empty() ? default_target_language() : OPT_GET("Tool/AI Analysis/Target Language")->GetString());
		target_language = new wxTextCtrl(this, -1, target);
		auto source = new wxTextCtrl(this, -1, to_wx(text), wxDefaultPosition, wxSize(-1, 80), wxTE_MULTILINE | wxTE_READONLY);
		result = new wxTextCtrl(this, -1, "", wxDefaultPosition, wxDefaultSize, wxTE_MULTILINE | wxTE_READONLY);

		auto lang_sizer = new wxBoxSizer(wxHORIZONTAL);
		lang_sizer->Add(new wxStaticText(this, -1, _("Target language")), wxSizerFlags().Center().Border(wxRIGHT));
		lang_sizer->Add(target_language, wxSizerFlags(1).Expand());

		auto buttons = new wxBoxSizer(wxHORIZONTAL);
		analyze_button = new wxButton(this, -1, _("Analyze"));
		auto copy = new wxButton(this, -1, _("Copy All"));
		auto settings = new wxButton(this, -1, _("Settings"));
		buttons->Add(analyze_button, wxSizerFlags().Border(wxRIGHT));
		buttons->Add(copy, wxSizerFlags().Border(wxRIGHT));
		buttons->Add(settings, wxSizerFlags().Border(wxRIGHT));
		buttons->AddStretchSpacer();
		buttons->Add(new wxButton(this, wxID_CLOSE, _("Close")));

		auto main = new wxBoxSizer(wxVERTICAL);
		main->Add(lang_sizer, wxSizerFlags().Expand().Border());
		main->Add(source, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		main->Add(result, wxSizerFlags(1).Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		main->Add(buttons, wxSizerFlags().Expand().Border(wxLEFT | wxRIGHT | wxBOTTOM));
		SetSizer(main);
		CenterOnParent();

		analyze_button->Bind(wxEVT_BUTTON, &DialogAIAnalysis::Analyze, this);
		copy->Bind(wxEVT_BUTTON, &DialogAIAnalysis::CopyAll, this);
		settings->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { DialogAIAnalysisSettings(this).ShowModal(); });
		Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CLOSE); }, wxID_CLOSE);
	}
};
}

void ShowAIAnalysisSettingsDialog(wxWindow *parent) {
	DialogAIAnalysisSettings(parent).ShowModal();
}

void ShowAIAnalysisDialog(agi::Context *c, std::string const& text) {
	std::string plain = text;
	if (plain.empty()) {
		if (auto line = c->selectionController->GetActiveLine())
			plain = line->GetStrippedText();
	}
	else {
		AssDialogue line;
		line.Text = boost::flyweight<std::string>(plain);
		plain = line.GetStrippedText();
	}

	DialogAIAnalysis(c->parent, plain).ShowModal();
}
