# Copyright (C) 2026 Francesco Nano
#
# This file is part of the Open Live Mixing System (OLMS).
#
# OLMS is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU General Public License for more details.
#
# Created with AI collaboration. Visit: https://openlivemixingsystem.org/

CXX       ?= g++
CLANGXX   ?= clang++
CXXFLAGS  ?= -O2 -std=c++20 -Wall -Wextra -Wpedantic -pthread
PKG_DEPS   = jack libavformat libavcodec libswresample libavutil
CPPFLAGS  += $(shell pkg-config --cflags $(PKG_DEPS))
LDLIBS    += $(shell pkg-config --libs $(PKG_DEPS)) -lpthread -lm

TARGET     = olms-player
TEST_BIN   = test_player
RTSAN_BIN  = test_player_rtsan

CORE_SRCS  = audio_decoder.cpp deck_engine.cpp control_server.cpp
CORE_HDRS  = audio_decoder.hpp deck_engine.hpp control_server.hpp ../media-gateway/spsc_ring.hpp

.PHONY: all test rtsan-test clean

all: $(TARGET)

$(TARGET): main.cpp $(CORE_SRCS) $(CORE_HDRS)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) -o $@ main.cpp $(CORE_SRCS) $(LDLIBS)

$(TEST_BIN): tests/test_player.cpp audio_decoder.cpp deck_engine.cpp audio_decoder.hpp deck_engine.hpp ../media-gateway/spsc_ring.hpp
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) -I. -o $@ tests/test_player.cpp audio_decoder.cpp deck_engine.cpp $(LDLIBS)

$(RTSAN_BIN): tests/test_player.cpp audio_decoder.cpp deck_engine.cpp audio_decoder.hpp deck_engine.hpp ../media-gateway/spsc_ring.hpp
	$(CLANGXX) -O1 -g -std=c++20 -Wall -Wextra -pthread -fsanitize=realtime -DOLMS_ENABLE_RTSAN=1 $(CPPFLAGS) -I. -o $@ tests/test_player.cpp audio_decoder.cpp deck_engine.cpp $(LDLIBS)

test: $(TEST_BIN)
	./$(TEST_BIN)

rtsan-test: $(RTSAN_BIN)
	RTSAN_OPTIONS=halt_on_error=1 ./$(RTSAN_BIN) --rtsan-only

clean:
	rm -f $(TARGET) $(TEST_BIN) $(RTSAN_BIN) *.o
