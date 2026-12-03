// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#pragma once

#include <cstdint>
#include <string>

struct EmuEnvState;

// Quick save states.
//
// A state holds the allocated guest memory pages (all-zero pages are left out and the rest is compressed, which keeps a
// state in the tens of megabytes instead of the whole 4 GiB address space), the CPU context of every guest thread and the
// kernel objects (semaphores, mutexes, event flags...). It is only valid for the run of the game that created it.
// The game has to be paused (menu open) when a state is saved or loaded.
namespace app::savestate {

constexpr int SLOT_COUNT = 3;

struct Result {
    bool ok = false;
    std::string message;
};

struct SlotInfo {
    bool exists = false;
    // true when the state belongs to the game that is running right now and can be loaded
    bool loadable = false;
    uint64_t bytes = 0;
    int64_t saved_unix_time = 0;
};

Result save(EmuEnvState &emuenv, int slot);
Result load(EmuEnvState &emuenv, int slot);
SlotInfo slot_info(EmuEnvState &emuenv, int slot);

} // namespace app::savestate
