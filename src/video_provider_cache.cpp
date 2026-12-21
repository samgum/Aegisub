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

#include "include/aegisub/video_provider.h"

#include "options.h"
#include "video_frame.h"


#include <cstdint>
#include <iterator>
#include <limits>
#include <list>
#include <unordered_map>

namespace {
size_t compute_max_cache_size(int64_t size_mb) {
	if (size_mb <= 0)
		return 0;
	constexpr size_t kBytesPerMiB = size_t{1} << 20;
	auto mb = static_cast<size_t>(size_mb);
	if (mb > std::numeric_limits<size_t>::max() / kBytesPerMiB)
		return std::numeric_limits<size_t>::max();
	return mb * kBytesPerMiB;
}

/// A video frame and its frame number
struct CachedFrame {
	VideoFrame frame;
	int frame_number;

	CachedFrame(VideoFrame const& frame, int frame_number)
	: frame(frame), frame_number(frame_number) { }

	CachedFrame(CachedFrame const&) = delete;
};

/// @class VideoProviderCache
/// @brief A wrapper around a video provider which provides LRU caching
class VideoProviderCache final : public VideoProvider {
	using Cache = std::list<CachedFrame>;
	/// The source provider to get frames from
	std::unique_ptr<VideoProvider> master;

	/// @brief Maximum size of the cache in bytes
	///
	/// Zero disables caching. A single frame larger than max_cache_size is
	/// still cached alone so repeated reads of the current frame hit cache.
	const size_t max_cache_size = compute_max_cache_size(OPT_GET("Provider/Video/Cache/Size")->GetInt());

	/// Cache of video frames with the most recently used ones at the front
	Cache cache;
	std::unordered_map<int, Cache::iterator> index;
	size_t total_size = 0;

public:
	VideoProviderCache(std::unique_ptr<VideoProvider> master) : master(std::move(master)) { }

	void GetFrame(int n, VideoFrame &frame) override;

	void SetColorSpace(agi::ycbcr::Header m) override {
		cache.clear();
		index.clear();
		total_size = 0;
		return master->SetColorSpace(m);
	}

	int GetFrameCount() const override             { return master->GetFrameCount(); }
	int GetWidth() const override                  { return master->GetWidth(); }
	int GetHeight() const override                 { return master->GetHeight(); }
	double GetDAR() const override                 { return master->GetDAR(); }
	agi::vfr::Framerate GetFPS() const override    { return master->GetFPS(); }
	std::vector<int> GetKeyFrames() const override { return master->GetKeyFrames(); }
	std::string GetWarning() const override        { return master->GetWarning(); }
	std::string GetDecoderName() const override    { return master->GetDecoderName(); }
	agi::ycbcr::header_colorspace GetColorSpace() const override     { return master->GetColorSpace(); }
	agi::ycbcr::header_colorspace GetRealColorSpace() const override { return master->GetRealColorSpace(); }
	bool IsHDRorWCG() const override { return master->IsHDRorWCG(); }
	bool ShouldSetVideoProperties() const override { return master->ShouldSetVideoProperties(); }
	bool HasAudio() const override                 { return master->HasAudio(); }
};

void VideoProviderCache::GetFrame(int n, VideoFrame &out) {
	auto hit = index.find(n);
	if (hit != index.end()) {
		cache.splice(cache.begin(), cache, hit->second); // Move to front
		hit->second = cache.begin();
		out = hit->second->frame;
		return;
	}

	master->GetFrame(n, out);

	// A zero cache budget means caching is disabled. Without this guard the
	// empty-list safety path below retained one full frame indefinitely.
	if (max_cache_size == 0)
		return;

	// Keep the exact byte budget when possible while reusing the last evicted
	// node's VideoFrame buffer in place (avoiding multi-megabyte reallocations
	// in steady-state playback). A single oversized frame is still cached alone.
	auto frame_size = out.data.size();
	while (!cache.empty() && (total_size > max_cache_size || frame_size > max_cache_size - total_size)) {
		auto victim = std::prev(cache.end());
		total_size -= victim->frame.data.size();
		index.erase(victim->frame_number);
		if (victim == cache.begin() || (total_size <= max_cache_size && frame_size <= max_cache_size - total_size)) {
			cache.splice(cache.begin(), cache, victim);
			victim->frame_number = n;
			victim->frame = out;
			index.emplace(n, victim);
			total_size += frame_size;
			return;
		}
		cache.erase(victim);
	}

	cache.emplace_front(out, n);
	index.emplace(n, cache.begin());
	total_size += frame_size;
}
}

std::unique_ptr<VideoProvider> CreateCacheVideoProvider(std::unique_ptr<VideoProvider> parent) {
	return std::make_unique<VideoProviderCache>(std::move(parent));
}
