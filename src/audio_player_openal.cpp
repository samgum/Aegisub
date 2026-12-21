// Copyright (c) 2007, Niels Martin Hansen
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
//   * Redistributions of source code must retain the above copyright notice,
//     this list of conditions and the following disclaimer.
//   * Redistributions in binary form must reproduce the above copyright notice,
//     this list of conditions and the following disclaimer in the documentation
//     and/or other materials provided with the distribution.
//   * Neither the name of the Aegisub Group nor the names of its contributors
//     may be used to endorse or promote products derived from this software
//     without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
// LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
// CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
// SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.
//
// Aegisub Project http://www.aegisub.org/

/// @file audio_player_openal.cpp
/// @brief OpenAL-based audio output
/// @ingroup audio_output
///

#ifdef WITH_OPENAL
#include "include/aegisub/audio_player.h"

#include "audio_sample_safety.h"
#include "audio_controller.h"
#include "utils.h"

#include <libaegisub/audio/provider.h>
#include <libaegisub/exception.h>
#include <libaegisub/log.h>

#ifdef __WINDOWS__
#include <al.h>
#include <alc.h>
#elif defined(__APPLE__)
#include <OpenAL/al.h>
#include <OpenAL/alc.h>
#else
#include <AL/al.h>
#include <AL/alc.h>
#endif

#include <vector>
#include <wx/timer.h>

#include <algorithm>
#include <cmath>

#ifdef WITH_SOUNDTOUCH
#include "audio_player_soundtouch.h"
#include <memory>
#endif

// Auto-link to OpenAL lib for MSVC
#ifdef _MSC_VER
#pragma comment(lib, "openal32.lib")
#endif

namespace {
class OpenALPlayer final : public AudioPlayer, wxTimer {
	std::unique_ptr<agi::AudioProvider> downmix_provider;
	agi::AudioProvider *provider;

	/// Number of OpenAL buffers to use
	static const ALsizei num_buffers = 16;

	bool playing = false; ///< Is audio currently playing?

	float volume = 1.f; ///< Current audio volume
	double playback_speed = 1.0; ///< Current playback speed
	ALsizei samplerate; ///< Sample rate of the audio
	int bpf; ///< Bytes per frame
	ALenum audio_format = AL_FORMAT_MONO16; ///< OpenAL sample format

#ifdef WITH_SOUNDTOUCH
	std::unique_ptr<SoundTouchAudioProcessor> tempo_processor; ///< SoundTouch tempo processor for pitch-preserving speed changes
#endif

	int64_t start_frame = 0; ///< First frame of playback
	int64_t cur_frame = 0; ///< Next frame to write to playback buffers
	int64_t end_frame = 0; ///< Last frame to play

	ALCdevice *device = nullptr; ///< OpenAL device handle
	ALCcontext *context = nullptr; ///< OpenAL sound context
	ALuint buffers[num_buffers]; ///< OpenAL sound buffers
	ALuint source = 0; ///< OpenAL playback source

	/// Index into buffers, first free (unqueued) buffer to be filled
	ALsizei buf_first_free = 0;

	/// Index into buffers, first queued (non-free) buffer
	ALsizei buf_first_queued = 0;

	/// Number of free buffers
	ALsizei buffers_free = 0;

	/// Number of buffers which have been fully played since playback was last started
	ALsizei buffers_played = 0;

	wxStopWatch playback_segment_timer;

	/// Buffer to decode audio into
	std::vector<char> decode_buffer;

	int64_t last_position = 0;

	/// Fill count OpenAL buffers
	void FillBuffers(ALsizei count);

	/// wxTimer override to periodically fill available buffers
	void Notify() override;

	void InitContext();
	void TeardownContext();

public:
	OpenALPlayer(agi::AudioProvider *provider);
	~OpenALPlayer();

	void Play(int64_t start,int64_t count) override;
	void Stop() override;
	bool IsPlaying() override { return playing; }

	int64_t GetEndPosition() override { return end_frame; }
	int64_t GetCurrentPosition() override;
	void SetEndPosition(int64_t pos) override;

	void SetVolume(double vol) override;
	void SetPlaybackSpeed(double speed) override;
};

bool NeedsDownmix(agi::AudioProvider *source_provider) {
	return source_provider->GetChannels() > 2;
}

OpenALPlayer::OpenALPlayer(agi::AudioProvider *source_provider)
: downmix_provider(NeedsDownmix(source_provider) ? agi::CreateMonoDownmixAudioProvider(source_provider) : nullptr)
, provider(downmix_provider.get() ? downmix_provider.get() : source_provider)
, samplerate(provider->GetSampleRate())
, bpf(provider->GetChannels() * provider->GetBytesPerSample())
{
	if (provider->GetBytesPerSample() != 2)
		throw AudioPlayerOpenError("OpenAL player requires 16-bit audio");
	if (provider->GetChannels() == 1)
		audio_format = AL_FORMAT_MONO16;
	else if (provider->GetChannels() == 2)
		audio_format = AL_FORMAT_STEREO16;
	else
		throw AudioPlayerOpenError("OpenAL player requires mono or stereo audio");

	device = alcOpenDevice(nullptr);
	if (!device) throw AudioPlayerOpenError("Failed opening default OpenAL device");

	// Determine buffer length — larger buffers prevent underruns on Rosetta 2
	decode_buffer.resize(samplerate * bpf / 4); // each buffer holds ~250ms of audio

#ifdef WITH_SOUNDTOUCH
	try {
		tempo_processor = std::make_unique<SoundTouchAudioProcessor>(provider);
	}
	catch (...) {
		// SoundTouch init failed, fall back to AL_PITCH speed changes
	}
#endif
}

OpenALPlayer::~OpenALPlayer()
{
	Stop();
	TeardownContext();
	alcCloseDevice(device);
}

void OpenALPlayer::InitContext()
{
	if (context) return;

	try {
		// Create context
		context = alcCreateContext(device, nullptr);
		if (!context) throw AudioPlayerOpenError("Failed creating OpenAL context");
		if (!alcMakeContextCurrent(context)) throw AudioPlayerOpenError("Failed selecting OpenAL context");

		// Clear error code
		alGetError();

		// Generate buffers
		alGenBuffers(num_buffers, buffers);
		if (alGetError() != AL_NO_ERROR) throw AudioPlayerOpenError("Error generating OpenAL buffers");

		// Generate source
		alGenSources(1, &source);
		if (alGetError() != AL_NO_ERROR) {
			alDeleteBuffers(num_buffers, buffers);
			throw AudioPlayerOpenError("Error generating OpenAL source");
		}
	}
	catch (...)
	{
		alcDestroyContext(context);
		context = nullptr;
		throw;
	}
}

void OpenALPlayer::TeardownContext()
{
	if (!context) return;
	alcMakeContextCurrent(context);
	alDeleteSources(1, &source);
	alDeleteBuffers(num_buffers, buffers);
	alcMakeContextCurrent(nullptr);
	alcDestroyContext(context);
	context = nullptr;
}

void OpenALPlayer::Play(int64_t start, int64_t count)
{
	InitContext();
	alcMakeContextCurrent(context);
	if (playing) {
		// Quick reset
		playing = false;
		alSourceStop(source);
		alSourcei(source, AL_BUFFER, 0);
	}

	// Set params
	start_frame = start;
	cur_frame = start;
	end_frame = start + count;
	playing = true;
	last_position = start;

	// Prepare buffers
	buffers_free = num_buffers;
	buffers_played = 0;
	buf_first_free = 0;
	buf_first_queued = 0;

#ifdef WITH_SOUNDTOUCH
	if (tempo_processor) {
		tempo_processor->Reset(start, start + count, playback_speed, volume);
	}
#endif

	FillBuffers(num_buffers);
	if (buffers_free == num_buffers) {
		Stop();
		return;
	}

	// And go!
#ifdef WITH_SOUNDTOUCH
	if (tempo_processor) {
		alSourcef(source, AL_PITCH, 1.0f);
	} else
#endif
	{
		alSourcef(source, AL_PITCH, (float)playback_speed);
	}
	alSourcePlay(source);
	wxTimer::Start(std::max(10, (int)(100 / playback_speed)));
	playback_segment_timer.Start();
}

void OpenALPlayer::Stop()
{
	if (!playing) return;

	// Stop the source but DO NOT destroy the context here. Destroying and
	// recreating the OpenAL context on every Play/Stop cycle causes
	// intermittent EXC_BAD_ACCESS crashes on macOS (Apple's OpenAL defers
	// context teardown to an async render thread, so alcDestroyContext racing
	// with that thread is UB). The context, source and buffers are created
	// once in InitContext (called from Play/ctor) and freed only in the
	// destructor.
	wxTimer::Stop();
	playing = false;

	if (context) {
		alcMakeContextCurrent(context);
		alSourceStop(source);
		alSourcei(source, AL_BUFFER, 0);
		alcMakeContextCurrent(nullptr);
	}

	start_frame = 0;
	cur_frame = 0;
	end_frame = 0;
}

void OpenALPlayer::FillBuffers(ALsizei count)
{
	InitContext();
	// Do the actual filling/queueing
	for (count = mid(1, count, buffers_free); count > 0; --count) {
#ifdef WITH_SOUNDTOUCH
		if (tempo_processor) {
			auto fill_len = tempo_processor->Fill(&decode_buffer[0], decode_buffer.size() / bpf);
			cur_frame = tempo_processor->GetInputFrame();
			if (fill_len == 0)
				break;
		} else
#endif
		{
			ALsizei fill_len = mid<ALsizei>(0, decode_buffer.size() / bpf, end_frame - cur_frame);
			if (fill_len <= 0)
				break;

			if (fill_len > 0) {
				// Get fill_len frames of audio
				provider->GetAudio(&decode_buffer[0], cur_frame, fill_len);
				AudioSampleSafety::ApplyGainLimiter(
					reinterpret_cast<int16_t *>(&decode_buffer[0]),
					(size_t)fill_len * provider->GetChannels(),
					volume);
			}
			if ((size_t)fill_len * bpf < decode_buffer.size())
				// And zerofill the rest
				memset(&decode_buffer[fill_len * bpf], 0, decode_buffer.size() - fill_len * bpf);

			cur_frame += fill_len;
		}

		alBufferData(buffers[buf_first_free], audio_format, &decode_buffer[0], decode_buffer.size(), samplerate);
		alSourceQueueBuffers(source, 1, &buffers[buf_first_free]); // FIXME: collect buffer handles and queue all at once instead of one at a time?
		buf_first_free = (buf_first_free + 1) % num_buffers;
		--buffers_free;
	}
}

void OpenALPlayer::Notify()
{
	InitContext();
	alcMakeContextCurrent(context);
	ALsizei newplayed;
	alGetSourcei(source, AL_BUFFERS_PROCESSED, &newplayed);

	LOG_D("player/audio/openal") << "buffers_played=" << buffers_played << " newplayed=" << newplayed;

	if (newplayed > 0) {
		// Reclaim buffers
		ALuint bufs[num_buffers];
		for (ALsizei i = 0; i < newplayed; ++i) {
			bufs[i] = buffers[buf_first_queued];
			buf_first_queued = (buf_first_queued + 1) % num_buffers;
		}
		alSourceUnqueueBuffers(source, newplayed, bufs);
		buffers_free += newplayed;

		// Update
		buffers_played += newplayed;
		playback_segment_timer.Start();

		// Fill more buffers
		FillBuffers(newplayed);
	}

	bool selected_audio_finished = cur_frame >= end_frame;
#ifdef WITH_SOUNDTOUCH
	if (tempo_processor)
		selected_audio_finished = tempo_processor->IsFinished();
#endif
	LOG_D("player/audio/openal") << "buffers played=" << buffers_played << " buffers free=" << buffers_free;

	// FillBuffers never queues an all-zero buffer after the selected audio.
	// Stop only after OpenAL has played and returned every buffer which contains
	// real output, avoiding both slow-playback truncation and PM_ToEnd silence.
	if (selected_audio_finished && buffers_free == num_buffers) {
		Stop();
	}
	else if (buffers_free < num_buffers) {
		ALint state = AL_STOPPED;
		alGetSourcei(source, AL_SOURCE_STATE, &state);
		if (state != AL_PLAYING) {
			alSourcePlay(source);
		}
	}
}

void OpenALPlayer::SetEndPosition(int64_t pos)
{
	if (pos == end_frame)
		return;

	if (playing) {
		// The OpenAL queue was built for the old range. Rebuild it from the
		// sample currently audible so shortening cannot leak stale audio and
		// extending cannot leave queued silence in front of new audio.
		// The final queued buffer may be zero-padded, so never restart an
		// extension beyond the old selected end even if AL_SAMPLE_OFFSET has
		// advanced through that padding.
		auto restart_position = std::max(start_frame, std::min(GetCurrentPosition(), std::min(end_frame, pos)));
		if (restart_position < pos)
			Play(restart_position, pos - restart_position);
		else
			Stop();
		return;
	}

	end_frame = pos;
}

void OpenALPlayer::SetVolume(double vol)
{
	volume = vol;
#ifdef WITH_SOUNDTOUCH
	if (tempo_processor)
		tempo_processor->SetVolume(vol);
#endif
}

void OpenALPlayer::SetPlaybackSpeed(double speed)
{
	auto new_speed = mid(0.25, speed, 4.0);
	if (std::abs(new_speed - playback_speed) < 0.001)
		return;
	if (!playing) {
		playback_speed = new_speed;
		return;
	}

#ifdef WITH_SOUNDTOUCH
	if (tempo_processor) {
		// Buffers already queued in OpenAL were rendered at the old tempo. Keep
		// the sample which is actually audible, discard that stale queue in
		// Play(), and rebuild SoundTouch at the new tempo from that position.
		auto restart_end = end_frame;
		auto restart_position = std::max(start_frame, std::min(GetCurrentPosition(), restart_end));
		playback_speed = new_speed;
		if (restart_position < restart_end)
			Play(restart_position, restart_end - restart_position);
		else
			Stop();
		return;
	}
#endif

	playback_speed = new_speed;

	if (context) {
		alcMakeContextCurrent(context);
		alSourcef(source, AL_PITCH, (float)playback_speed);
		if (playing)
			wxTimer::Start(std::max(10, (int)(100 / playback_speed)));
	}
}

int64_t OpenALPlayer::GetCurrentPosition()
{
	if (!playing || !context)
		return start_frame;

	alcMakeContextCurrent(context);
	ALint processed = 0;
	ALint sample_offset = 0;
	alGetSourcei(source, AL_BUFFERS_PROCESSED, &processed);
	alGetSourcei(source, AL_SAMPLE_OFFSET, &sample_offset);

	int64_t buffer_frames = decode_buffer.size() / bpf;
	int64_t output_frames = (buffers_played + std::max<ALint>(0, processed)) * buffer_frames + std::max<ALint>(0, sample_offset);

#ifdef WITH_SOUNDTOUCH
	if (tempo_processor)
		output_frames = static_cast<int64_t>(std::lround(output_frames * playback_speed));
#endif

	// Without SoundTouch, AL_SAMPLE_OFFSET and processed buffer counts already
	// describe progress through the source sample data. AL_PITCH changes how
	// quickly those source samples are consumed, so applying playback_speed
	// again here would double-correct the reported position.

	int64_t real = std::min<int64_t>(end_frame, std::max<int64_t>(start_frame, start_frame + output_frames));
	if (real < last_position)
		real = last_position;
	else
		last_position = real;

	return real;
}
}

std::unique_ptr<AudioPlayer> CreateOpenALPlayer(agi::AudioProvider *provider, wxWindow *)
{
	return std::make_unique<OpenALPlayer>(provider);
}

#endif // WITH_OPENAL
