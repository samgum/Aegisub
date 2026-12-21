// Minimal non-GUI AssFile/AssDialogue/AssStyle stubs for real C++ collaboration sync behavior tests.
#include "../../src/ass_attachment.h"
#include "../../src/ass_dialogue.h"
#include "../../src/ass_file.h"
#include "../../src/ass_info.h"
#include "../../src/ass_style.h"

AssFile::AssFile() = default;
AssFile::~AssFile() {
	Events.clear_and_dispose([](AssDialogue *line) { delete line; });
	Styles.clear_and_dispose([](AssStyle *style) { delete style; });
}

EntryList<AssDialogue>::iterator AssFile::iterator_to(AssDialogue& line) {
	using l = EntryList<AssDialogue>;
	bool in_list = !l::node_algorithms::inited(l::value_traits::to_node_ptr(line));
	return in_list ? Events.iterator_to(line) : Events.end();
}

AssDialogue::AssDialogue() { Id = 0; }
AssDialogue::~AssDialogue() = default;

AssStyle::AssStyle() : Margin{{10, 10, 10}} {}
AssStyle::AssStyle(std::string_view raw, int) : data(raw), Margin{{10, 10, 10}} {}
AssEntryGroup AssStyle::Group() const { return AssEntryGroup::STYLE; }

AssEntryGroup AssAttachment::Group() const { return AssEntryGroup::FONT; }
