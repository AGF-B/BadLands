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

#include <cstdarg>
#include <cstddef>
#include <cstdint>

#include <shared/efi/efi.h>

#include <interrupts/CoreDump.hpp>
#include <interrupts/Panic.hpp>
#include <interrupts/RuntimeSvc.hpp>

#include <sched/Self.hpp>

#include <log/Log.hpp>
#include <screen/Text.hpp>

namespace {
	[[noreturn]] static void kernelPanicShutdownFailed() {
		TextScreen::puts("------ KERNEL PANIC (MAXIMAL SEVERITY) ------\n\r");
		TextScreen::puts("Software shutdown failed, please perform a hard reset manually\n\r");
		TextScreen::puts("Press the power button for an extended period of time.\n\r");
		while (1);
	}

	[[noreturn]] static void kernelPanicShutdownSecondary(const EFI_RUNTIME_SERVICES* rtServices) {
		TextScreen::puts("KERNEL PANIC (HIGH SEVERITY): COULD NOT GET CURRENT TIME\n\r");
		TextScreen::puts("Switching to secondary method, shutting down soon...\n\r");

		// should be enough ticks to show the message
		for (size_t i = 0; i < 80000000; ++i) {
			__asm__ volatile("outb %b0, %w1" :: "a"(0), "Nd"(0x80) : "memory");
		}

		rtServices->ResetSystem(EfiResetShutdown, EFI_ABORTED, 0, nullptr);
		kernelPanicShutdownFailed();
	}
}

namespace Panic {
	[[noreturn]] void PanicWithoutLog(const char* msg) {
		// does not print log, but still disables it
		Log::preparePanic();

		TextScreen::puts("\n\r------ KERNEL PANIC ------\n\r");

		if (msg != nullptr) {
			TextScreen::puts("\t\t ");
			TextScreen::puts(msg);
			TextScreen::puts("\n\r");
		}

		UnattachedSelf::ForceHalt();
	}

    [[noreturn]] void Panic(const char* msg) {
		Log::preparePanic();
		Log::triggerPanic();

        TextScreen::puts("\n\r------ KERNEL PANIC ------\n\r");

        if (msg != nullptr) {
            TextScreen::puts("\t\t ");
            TextScreen::puts(msg);
            TextScreen::puts("\n\r");
        }

        UnattachedSelf::ForceHalt();
    }

	[[noreturn]] void PanicEx(const char* format_msg, ...) {
		Log::preparePanic();
		Log::triggerPanic();

		TextScreen::puts("\n\r------ KERNEL PANIC ------\n\r");

		if (format_msg != nullptr) {
			va_list args;
			va_start(args, format_msg);

			TextScreen::vprintf(format_msg, args);
			TextScreen::puts("\n\r");

			va_end(args);
		}

		UnattachedSelf::ForceHalt();
	}

	[[noreturn]] void Panic(void* panic_stack, const char* msg, uint64_t errv) {
		Log::preparePanic();
		Log::triggerPanic();

		TextScreen::puts("\n\r------ KERNEL PANIC ------\n\r");

		if (msg != nullptr) {
			TextScreen::puts("\t\t ");
			TextScreen::puts(msg);
			TextScreen::puts("\n\r");
		}

		Panic::DumpCore(panic_stack, errv);

		UnattachedSelf::ForceHalt();
	}


    [[noreturn]] void PanicShutdown(const char* msg) {
		Log::preparePanic();
		Log::triggerPanic();

		auto* rtServices = Runtime::GetServices();

		TextScreen::puts("------ KERNEL PANIC SHUTDOWN ------\n\r");
		TextScreen::puts("\tREASON: ");
		TextScreen::puts(msg);
		TextScreen::puts("\n\rShutting down in 10 seconds...\n\r");

		EFI_TIME time1, time2;
		EFI_STATUS status = rtServices->GetTime(&time1, nullptr);
		if (status != EFI_SUCCESS) {
			kernelPanicShutdownSecondary(rtServices);
		}

		uint64_t elapsed = 0;

		while (elapsed < 10) {
			if (elapsed % 2 == 0) {
				status = rtServices->GetTime(&time2, nullptr);
				if (status != EFI_SUCCESS) {
					kernelPanicShutdownSecondary(rtServices);
				}
				else if (time1.Second != time2.Second) {
					++elapsed;
				}
			}
			else {
				status = rtServices->GetTime(&time1, nullptr);
				if (status != EFI_SUCCESS) {
					kernelPanicShutdownSecondary(rtServices);
				}
				else if (time1.Second != time2.Second) {
					++elapsed;
				}
			}
		}

		rtServices->ResetSystem(EfiResetShutdown, EFI_ABORTED, 0, nullptr);
		kernelPanicShutdownSecondary(rtServices);
	}
}