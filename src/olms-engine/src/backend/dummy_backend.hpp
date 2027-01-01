// Copyright (C) 2026 Francesco Nano
//
// This file is part of the Open Live Mixing System (OLMS).
//
// OLMS is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// Created with AI collaboration. Visit: https://openlivemixingsystem.org/

#ifndef OLMS_ENGINE_DUMMY_BACKEND_HPP
#define OLMS_ENGINE_DUMMY_BACKEND_HPP

#include "backend/audio_backend.hpp"

namespace olms::backend {

class DummyBackend final : public AudioBackend {
public:
    DummyBackend(uint32_t sample_rate, uint32_t block_size, uint64_t num_blocks) noexcept;

    bool run(graph::MixerEngine& engine,
             const std::atomic<bool>& stop_flag,
             BackendStats& out_stats) noexcept override;

private:
    uint32_t sample_rate_;
    uint32_t block_size_;
    uint64_t num_blocks_;
};

} // namespace olms::backend

#endif // OLMS_ENGINE_DUMMY_BACKEND_HPP
