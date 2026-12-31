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

CXX      ?= g++
CXXFLAGS ?= -O2 -std=c++20 -Wall -Wextra -Wpedantic
PKG_DEPS  = jack opus
CPPFLAGS += $(shell pkg-config --cflags $(PKG_DEPS))
LDLIBS   += $(shell pkg-config --libs $(PKG_DEPS)) -ldatachannel -lpthread

TARGET = olms-media-gateway
SRCS   = main.cpp
HDRS   = spsc_ring.hpp

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRCS) $(HDRS)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) -o $@ $(SRCS) $(LDLIBS)

clean:
	rm -f $(TARGET)
