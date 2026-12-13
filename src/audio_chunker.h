// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#pragma once

#include <atomic>
#include <cstdint>
#include <vector>

namespace agi { class AudioProvider; }

namespace agi::audio_chunk {

struct ChunkPlan {
	int index = 0;
	int64_t start_ms = 0;
	int64_t end_ms = 0;
};

/// Build a valid RIFF/WAVE 16-bit mono PCM buffer from mono PCM samples.
std::vector<uint8_t> BuildWavFromMonoPcm(std::vector<int16_t> const& pcm, int sample_rate = 16000);

/// Plan silence-aware chunks across [range_start_ms, range_end_ms] for long audio/movies.
/// Searches within +/- search_window_seconds around each target split boundary and cuts
/// at the lowest RMS energy valley so speech/dialogue is rarely split mid-word.
std::vector<ChunkPlan> PlanSilenceAwareChunks(
	agi::AudioProvider const& provider,
	int64_t range_start_ms,
	int64_t range_end_ms,
	int chunk_seconds = 300,
	int search_window_seconds = 20,
	std::atomic_bool const* cancel_flag = nullptr);

/// Stream-read audio from provider in [start_ms, end_ms], mix down to mono,
/// resample to 16 kHz 16-bit signed PCM, and return a complete WAV file buffer.
std::vector<uint8_t> ExtractMono16kWav(
	agi::AudioProvider const& provider,
	int64_t start_ms,
	int64_t end_ms,
	std::atomic_bool const* cancel_flag = nullptr);

} // namespace agi::audio_chunk
