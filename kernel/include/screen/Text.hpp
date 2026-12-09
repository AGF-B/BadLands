// SPDX-License-Identifier: GPL-3.0-only
//
// Copyright (C) 2026 Alexandre Boissiere
// This file is part of the BadLands operating system.
//
// This program is free software: you can redistribute it and/or modify it under the terms of the
// GNU General Public License as published by the Free Software Foundation, version 3.
// This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
// without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
// See the GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along with this program.
// If not, see <https://www.gnu.org/licenses/>. 

#pragma once

#include <cstdarg>
#include <cstddef>
#include <cstdint>

namespace TextScreen {
	void Setup();

	void putcAt(char c, uint32_t x, uint32_t y);
	void putc(char c);
	void puts(const char* s);
	void blitText(const char* src, size_t length);
	void clear();

	// Implemented in log/Format.cpp
	void vprintf(const char* format, va_list vlist);
	void printf(const char* format, ...);
}
