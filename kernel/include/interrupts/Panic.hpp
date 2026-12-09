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

#include <cstdint>

#include <shared/efi/efi.h>

namespace Panic {
	[[noreturn]] void PanicWithoutLog(const char* msg);
	[[noreturn]] void Panic(const char* msg);
	[[noreturn]] void PanicEx(const char* format_msg, ...);
	[[noreturn]] void Panic(void* panic_stack, const char* msg, uint64_t errv);
	[[noreturn]] void PanicShutdown(const char* msg);
}
