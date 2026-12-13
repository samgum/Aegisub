// Isolate the actual readers from application UI and style-catalog setup.
// Keep the real AssFile intrusive event list, AssDialogue fields, agi::Time,
// options and file I/O; the tests inspect exactly what ReadFile inserts.
#include "../../src/ass_attachment.h"
#include "../../src/ass_dialogue.h"
#include "../../src/ass_info.h"
#include "../../src/ass_karaoke.h"
#include "../../src/ass_style.h"
#include "../../src/ass_file.h"
#include "../../src/options.h"
#include "../../src/subtitle_format.h"

#include <libaegisub/ass/karaoke.h>

#include <algorithm>
#include <cctype>

agi::Options *config::opt = nullptr;

AssFile::AssFile() = default;
AssFile::~AssFile() {
	Events.clear_and_dispose([](AssDialogue *line) { delete line; });
}
void AssFile::LoadDefault(bool, std::string const&) { }
std::string_view AssFile::GetScriptInfo(std::string_view key) const {
	for (auto const& info : Info) {
		if (info.Key() == key)
			return info.Value();
	}
	return {};
}
void AssFile::SetScriptInfo(std::string_view key, std::string_view value) {
	for (auto& info : Info) {
		if (info.Key() == key) {
			info.SetValue(std::string(value));
			return;
		}
	}
	Info.emplace_back(std::string(key), std::string(value));
}
AssDialogue::AssDialogue() { Id = 0; }
AssDialogue::~AssDialogue() = default;
std::string AssDialogue::GetStrippedText() const {
	std::string const& raw = Text.get();
	std::string out;
	out.reserve(raw.size());
	bool in_brace = false;
	for (char c : raw) {
		if (c == '{') { in_brace = true; continue; }
		if (c == '}') { in_brace = false; continue; }
		if (!in_brace) out.push_back(c);
	}
	return out;
}

std::vector<agi::ass::KaraokeSyllable> ParseKaraokeSyllables(const AssDialogue *line) {
	std::vector<agi::ass::KaraokeSyllable> syls;
	if (!line) return syls;
	agi::ass::KaraokeSyllable cur;
	cur.start_time = line->Start;
	cur.duration = 0;
	cur.tag_type = "\\k";
	std::string const& s = line->Text.get();
	size_t i = 0;
	while (i < s.size()) {
		if (s[i] == '{') {
			size_t close = s.find('}', i + 1);
			if (close == std::string::npos) break;
			std::string block = s.substr(i + 1, close - i - 1);
			size_t pos = 0;
			while ((pos = block.find('\\', pos)) != std::string::npos) {
				size_t p = pos + 1;
				if (p < block.size() && (block[p] == 'k' || block[p] == 'K')) {
					char kch = block[p++];
					std::string tag = "\\";
					tag.push_back(kch == 'K' ? 'k' : kch);
					if (kch == 'K') tag.push_back('f');
					else if (p < block.size() && (block[p] == 'f' || block[p] == 'o')) tag.push_back(block[p++]);
					int val = 0;
					while (p < block.size() && std::isdigit(static_cast<unsigned char>(block[p])))
						val = val * 10 + (block[p++] - '0');
					if (cur.duration > 0 || !cur.text.empty()) {
						syls.push_back(cur);
						cur.text.clear();
					}
					cur.tag_type = tag;
					cur.start_time += cur.duration;
					cur.duration = val * 10;
				}
				pos = p;
			}
			i = close + 1;
		}
		else {
			cur.text.push_back(s[i++]);
		}
	}
	syls.push_back(cur);
	return syls;
}

SubtitleFormat::SubtitleFormat(std::string_view name) : name(name) { }
bool SubtitleFormat::CanReadFile(agi::fs::path const&, const char*) const { return false; }
bool SubtitleFormat::CanWriteFile(agi::fs::path const&) const { return false; }
bool SubtitleFormat::CanSave(const AssFile*) const { return false; }

AssEntryGroup AssAttachment::Group() const { return AssEntryGroup::FONT; }
