// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#include "audio_chunker.h"

#include <libaegisub/audio/provider.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace agi::audio_chunk {
namespace {

constexpr int kTargetSampleRate = 16000;

void append_u16_le(std::vector<uint8_t>& out, uint16_t v) {
	out.push_back(static_cast<uint8_t>(v & 0xFF));
	out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void append_u32_le(std::vector<uint8_t>& out, uint32_t v) {
	out.push_back(static_cast<uint8_t>(v & 0xFF));
	out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
	out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
	out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

// Convert a block of interleaved provider samples into normalized mono float [-1.0, 1.0].
void decode_block_to_mono_float(
	agi::AudioProvider const& provider,
	int64_t start_sample,
	int64_t count,
	std::vector<uint8_t>& raw_buf,
	std::vector<float>& mono_out)
{
	mono_out.assign(static_cast<size_t>(count), 0.0f);
	if (count <= 0) return;

	int ch = std::max(1, provider.GetChannels());
	int bps = std::max(1, provider.GetBytesPerSample());
	bool is_float = provider.AreSamplesFloat();

	size_t bytes_needed = static_cast<size_t>(count) * static_cast<size_t>(ch) * static_cast<size_t>(bps);
	if (raw_buf.size() < bytes_needed)
		raw_buf.resize(bytes_needed);

	provider.GetAudio(raw_buf.data(), start_sample, count);

	float inv_ch = 1.0f / static_cast<float>(ch);
	if (is_float && bps == 4) {
		auto const* src = reinterpret_cast<float const*>(raw_buf.data());
		for (int64_t i = 0; i < count; ++i) {
			float sum = 0.0f;
			for (int c = 0; c < ch; ++c)
				sum += src[i * ch + c];
			mono_out[static_cast<size_t>(i)] = std::clamp(sum * inv_ch, -1.0f, 1.0f);
		}
	}
	else if (is_float && bps == 8) {
		auto const* src = reinterpret_cast<double const*>(raw_buf.data());
		for (int64_t i = 0; i < count; ++i) {
			double sum = 0.0;
			for (int c = 0; c < ch; ++c)
				sum += src[i * ch + c];
			mono_out[static_cast<size_t>(i)] = static_cast<float>(std::clamp(sum * inv_ch, -1.0, 1.0));
		}
	}
	else if (!is_float && bps == 2) {
		auto const* src = reinterpret_cast<int16_t const*>(raw_buf.data());
		constexpr float scale = 1.0f / 32768.0f;
		for (int64_t i = 0; i < count; ++i) {
			float sum = 0.0f;
			for (int c = 0; c < ch; ++c)
				sum += static_cast<float>(src[i * ch + c]) * scale;
			mono_out[static_cast<size_t>(i)] = std::clamp(sum * inv_ch, -1.0f, 1.0f);
		}
	}
	else if (!is_float && bps == 4) {
		auto const* src = reinterpret_cast<int32_t const*>(raw_buf.data());
		constexpr double scale = 1.0 / 2147483648.0;
		for (int64_t i = 0; i < count; ++i) {
			double sum = 0.0;
			for (int c = 0; c < ch; ++c)
				sum += static_cast<double>(src[i * ch + c]) * scale;
			mono_out[static_cast<size_t>(i)] = static_cast<float>(std::clamp(sum * inv_ch, -1.0, 1.0));
		}
	}
	else if (!is_float && bps == 1) {
		auto const* src = raw_buf.data();
		for (int64_t i = 0; i < count; ++i) {
			float sum = 0.0f;
			for (int c = 0; c < ch; ++c)
				sum += (static_cast<float>(src[i * ch + c]) - 128.0f) / 128.0f;
			mono_out[static_cast<size_t>(i)] = std::clamp(sum * inv_ch, -1.0f, 1.0f);
		}
	}
	else if (!is_float && bps == 3) {
		auto const* src = raw_buf.data();
		constexpr double scale = 1.0 / 8388608.0;
		for (int64_t i = 0; i < count; ++i) {
			double sum = 0.0;
			for (int c = 0; c < ch; ++c) {
				size_t off = static_cast<size_t>((i * ch + c) * 3);
				int32_t v = static_cast<int32_t>(src[off])
					| (static_cast<int32_t>(src[off + 1]) << 8)
					| (static_cast<int32_t>(src[off + 2]) << 16);
				if (v & 0x800000) v |= ~0xFFFFFF;
				sum += static_cast<double>(v) * scale;
			}
			mono_out[static_cast<size_t>(i)] = static_cast<float>(std::clamp(sum * inv_ch, -1.0, 1.0));
		}
	}
}

int64_t find_quietest_split_ms(
	agi::AudioProvider const& provider,
	int64_t target_ms,
	int64_t min_ms,
	int64_t max_ms,
	std::atomic_bool const* cancel_flag)
{
	int sr = provider.GetSampleRate();
	if (sr <= 0 || max_ms <= min_ms)
		return target_ms;

	int64_t win_ms = 50;
	int64_t win_samples = std::max<int64_t>(1, (static_cast<int64_t>(sr) * win_ms) / 1000);
	int64_t total_samples = provider.GetNumSampleFrames();

	std::vector<uint8_t> raw_buf;
	std::vector<float> mono_buf;

	double best_score = 1e30;
	int64_t best_ms = target_ms;

	for (int64_t ms = min_ms; ms <= max_ms; ms += win_ms) {
		if (cancel_flag && cancel_flag->load())
			break;
		int64_t s = (ms * sr) / 1000;
		if (s < 0 || s >= total_samples) continue;
		int64_t cnt = std::min(win_samples, total_samples - s);
		if (cnt <= 0) continue;

		decode_block_to_mono_float(provider, s, cnt, raw_buf, mono_buf);
		double energy = 0.0;
		for (float v : mono_buf)
			energy += static_cast<double>(v) * static_cast<double>(v);
		double rms = std::sqrt(energy / static_cast<double>(cnt));

		// Slight preference for staying close to target_ms when energies are tied (pure silence).
		double dist_ratio = static_cast<double>(std::llabs(ms - target_ms)) / std::max<double>(1.0, static_cast<double>(max_ms - min_ms));
		double score = rms + dist_ratio * 0.002;
		if (score < best_score) {
			best_score = score;
			best_ms = ms + win_ms / 2;
		}
	}
	return std::clamp(best_ms, min_ms, max_ms);
}

} // namespace

std::vector<uint8_t> BuildWavFromMonoPcm(std::vector<int16_t> const& pcm, int sample_rate) {
	uint32_t data_bytes = static_cast<uint32_t>(pcm.size() * sizeof(int16_t));
	uint32_t riff_size = 36u + data_bytes;
	uint32_t byte_rate = static_cast<uint32_t>(sample_rate) * 2u;

	std::vector<uint8_t> out;
	out.reserve(44 + data_bytes);
	out.insert(out.end(), {'R', 'I', 'F', 'F'});
	append_u32_le(out, riff_size);
	out.insert(out.end(), {'W', 'A', 'V', 'E'});
	out.insert(out.end(), {'f', 'm', 't', ' '});
	append_u32_le(out, 16u);                  // PCM fmt chunk size
	append_u16_le(out, 1u);                   // AudioFormat = PCM
	append_u16_le(out, 1u);                   // NumChannels = 1 (mono)
	append_u32_le(out, static_cast<uint32_t>(sample_rate));
	append_u32_le(out, byte_rate);
	append_u16_le(out, 2u);                   // BlockAlign
	append_u16_le(out, 16u);                  // BitsPerSample
	out.insert(out.end(), {'d', 'a', 't', 'a'});
	append_u32_le(out, data_bytes);

	if (data_bytes > 0) {
		size_t base = out.size();
		out.resize(base + data_bytes);
		std::memcpy(out.data() + base, pcm.data(), data_bytes);
	}
	return out;
}

std::vector<ChunkPlan> PlanSilenceAwareChunks(
	agi::AudioProvider const& provider,
	int64_t range_start_ms,
	int64_t range_end_ms,
	int chunk_seconds,
	int search_window_seconds,
	std::atomic_bool const* cancel_flag)
{
	std::vector<ChunkPlan> plans;
	int sr = provider.GetSampleRate();
	int64_t total_ms = (sr > 0) ? (provider.GetNumSampleFrames() * 1000) / sr : 0;
	if (total_ms <= 0)
		return plans;

	range_start_ms = std::clamp<int64_t>(range_start_ms, 0, total_ms);
	if (range_end_ms <= 0 || range_end_ms > total_ms)
		range_end_ms = total_ms;
	if (range_end_ms <= range_start_ms)
		return plans;

	int64_t chunk_ms = static_cast<int64_t>(std::clamp(chunk_seconds, 30, 900)) * 1000;
	int64_t window_ms = static_cast<int64_t>(std::clamp(search_window_seconds, 0, 60)) * 1000;
	int64_t min_tail_ms = std::min<int64_t>(20000, chunk_ms / 4);

	int64_t cursor = range_start_ms;
	int idx = 0;
	while (cursor < range_end_ms) {
		if (cancel_flag && cancel_flag->load())
			break;

		int64_t remaining = range_end_ms - cursor;
		if (remaining <= chunk_ms + min_tail_ms) {
			plans.push_back({ idx++, cursor, range_end_ms });
			break;
		}

		int64_t target = cursor + chunk_ms;
		int64_t search_min = std::max(cursor + 15000, target - window_ms);
		int64_t search_max = std::min(range_end_ms - 15000, target + window_ms);
		int64_t cut = target;
		if (window_ms > 0 && search_max > search_min)
			cut = find_quietest_split_ms(provider, target, search_min, search_max, cancel_flag);

		if (cut <= cursor)
			cut = std::min(range_end_ms, cursor + chunk_ms);

		plans.push_back({ idx++, cursor, cut });
		cursor = cut;
	}
	return plans;
}

std::vector<uint8_t> ExtractMono16kWav(
	agi::AudioProvider const& provider,
	int64_t start_ms,
	int64_t end_ms,
	std::atomic_bool const* cancel_flag)
{
	int sr = provider.GetSampleRate();
	int64_t total_samples = provider.GetNumSampleFrames();
	if (sr <= 0 || total_samples <= 0 || end_ms <= start_ms)
		return {};

	int64_t start_sample = std::clamp<int64_t>((start_ms * sr) / 1000, 0, total_samples);
	int64_t end_sample = std::clamp<int64_t>((end_ms * sr) / 1000, start_sample, total_samples);
	int64_t src_count = end_sample - start_sample;
	if (src_count <= 0)
		return {};

	int64_t dst_count = std::max<int64_t>(1, (src_count * kTargetSampleRate + sr / 2) / sr);
	std::vector<int16_t> out_pcm;
	out_pcm.reserve(static_cast<size_t>(dst_count));

	// Stream in chunks of 65536 source samples (~1.4s at 48kHz) so RAM usage stays tiny.
	constexpr int64_t kBlockSamples = 65536;
	std::vector<uint8_t> raw_buf;
	std::vector<float> mono_buf;

	double ratio = static_cast<double>(sr) / static_cast<double>(kTargetSampleRate);
	int64_t dst_idx = 0;

	for (int64_t block_offset = 0; block_offset < src_count; block_offset += kBlockSamples) {
		if (cancel_flag && cancel_flag->load())
			return {};

		// Read 1 extra sample of lookahead for clean linear interpolation at block boundaries.
		int64_t avail = std::min(kBlockSamples + 1, src_count - block_offset);
		decode_block_to_mono_float(provider, start_sample + block_offset, avail, raw_buf, mono_buf);

		int64_t block_limit = std::min(block_offset + kBlockSamples, src_count);
		while (dst_idx < dst_count) {
			double src_pos = static_cast<double>(dst_idx) * ratio;
			if (src_pos >= static_cast<double>(block_limit) && block_limit < src_count)
				break;

			double rel = src_pos - static_cast<double>(block_offset);
			if (rel < 0.0) rel = 0.0;
			int64_t i0 = static_cast<int64_t>(rel);
			if (i0 >= avail) i0 = avail - 1;
			int64_t i1 = std::min(i0 + 1, avail - 1);
			float frac = static_cast<float>(rel - static_cast<double>(i0));
			float sample = mono_buf[static_cast<size_t>(i0)] * (1.0f - frac)
				+ mono_buf[static_cast<size_t>(i1)] * frac;

			int32_t scaled = static_cast<int32_t>(std::lrint(std::clamp(sample, -1.0f, 1.0f) * 32767.0f));
			out_pcm.push_back(static_cast<int16_t>(std::clamp(scaled, -32768, 32767)));
			++dst_idx;
		}
	}

	return BuildWavFromMonoPcm(out_pcm, kTargetSampleRate);
}

} // namespace agi::audio_chunk
