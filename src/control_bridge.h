// Copyright (c) 2026
//
// Permission to use, copy, modify, and distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.

#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace agi {
struct Context;

class ControlBridge {
	struct Impl;
	std::shared_ptr<Impl> impl;

public:
	explicit ControlBridge(Context *context);
	~ControlBridge();

	ControlBridge(ControlBridge const&) = delete;
	ControlBridge& operator=(ControlBridge const&) = delete;

	bool Start(uint16_t preferred_port = 0);
	void Stop();

	bool IsRunning() const;
	uint16_t Port() const;
	std::string Token() const;
	std::string InfoFilePath() const;
	std::string BaseUrl() const;
};

} // namespace agi
