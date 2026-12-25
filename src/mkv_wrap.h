// Copyright (c) 2013, Thomas Goyne <plorkyeran@aegisub.org>
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
// WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
// ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
// WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
// ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
// OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
//
// Aegisub Project http://www.aegisub.org/

#pragma once

#include <libaegisub/exception.h>
#include <libaegisub/fs.h>

#include <string>
#include <vector>

DEFINE_EXCEPTION(MatroskaException, agi::Exception);

class AssFile;

struct MatroskaSubtitleTrack {
	unsigned track_number = 0;
	std::string codec_id;
	std::string language;
	std::string name;

	std::string DisplayName() const;
};

class MatroskaWrapper {
public:
	/// Temporarily pre-select a Matroska subtitle track for the next GetSubtitles call.
	class ScopedPreferredTrack {
		int previous_track;
	public:
		explicit ScopedPreferredTrack(unsigned track_number);
		~ScopedPreferredTrack();
		ScopedPreferredTrack(ScopedPreferredTrack const&) = delete;
		ScopedPreferredTrack& operator=(ScopedPreferredTrack const&) = delete;
	};

	/// Check if the file is a matroska file with at least one subtitle track
	static bool HasSubtitles(agi::fs::path const& filename);
	/// List all recognized text subtitle tracks in a matroska file
	static std::vector<MatroskaSubtitleTrack> GetSubtitleTracks(agi::fs::path const& filename);
	/// Load subtitles from a matroska file
	static void GetSubtitles(agi::fs::path const& filename, AssFile *target);
};
