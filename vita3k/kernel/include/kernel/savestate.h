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

// Kernel side of the save states: threads and kernel objects (semaphores, mutexes, event flags...).
// Everything here is only valid inside one emulator session, so records are written as raw host-endian bytes.

#include <cpu/common.h>
#include <kernel/thread/thread_state.h>
#include <kernel/types.h>
#include <mem/ptr.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

struct KernelState;
struct MemState;

// What a parked thread looks like from the outside, filled by ThreadState::savestate_view
struct SaveStateThreadView {
    ThreadStatus status = ThreadStatus::dormant;
    int call_level = 0;
    bool delete_requested = false;
    bool exit_requested = false;
    bool stopped_for_process_exit = false;
    bool inside_hle = false;
    uint64_t hle_enters = 0;
    uint64_t hle_returns = 0;
    uint32_t wait_seq = 0;
    uint32_t last_import_nid = 0;
    const char *wait_prim_kind = nullptr;
    SceUID wait_prim_uid = 0;
    uint32_t wait_extra = 0;
    uint32_t returned_value = 0;
    uint32_t tpidruro = 0;
    CPUContext ctx;
    CPUContext init_ctx;
};

namespace kernel_savestate {

// Minimal binary writer / reader for the raw records
class Writer {
public:
    template <typename T>
    void pod(const T &value) {
        static_assert(std::is_trivially_copyable_v<T>);
        const auto *bytes = reinterpret_cast<const uint8_t *>(&value);
        buffer.insert(buffer.end(), bytes, bytes + sizeof(T));
    }
    void str(const std::string &value) {
        pod<uint32_t>(static_cast<uint32_t>(value.size()));
        buffer.insert(buffer.end(), value.begin(), value.end());
    }
    std::vector<uint8_t> buffer;
};

class Reader {
public:
    Reader(const uint8_t *data, size_t size)
        : cursor(data)
        , end(data + size) {}

    template <typename T>
    T pod() {
        static_assert(std::is_trivially_copyable_v<T>);
        T value{};
        if (static_cast<size_t>(end - cursor) < sizeof(T)) {
            ok = false;
            cursor = end;
            return value;
        }
        std::memcpy(&value, cursor, sizeof(T));
        cursor += sizeof(T);
        return value;
    }
    std::string str() {
        const uint32_t size = pod<uint32_t>();
        if (!ok || static_cast<size_t>(end - cursor) < size) {
            ok = false;
            cursor = end;
            return {};
        }
        std::string value(reinterpret_cast<const char *>(cursor), size);
        cursor += size;
        return value;
    }
    void bytes(void *dest, size_t size) {
        if (!ok || static_cast<size_t>(end - cursor) < size) {
            ok = false;
            cursor = end;
            return;
        }
        std::memcpy(dest, cursor, size);
        cursor += size;
    }
    bool ok = true;

private:
    const uint8_t *cursor;
    const uint8_t *end;
};

// A thread that waits on a condition variable: its mutex has to be re-owned for a moment when it is brought back
struct CondWaiter {
    SceUID thread_id = 0;
    SceUID cond_uid = 0;
    SceUID mutex_uid = 0;
};

// The world must be stopped. Fills `out` with one record per guest thread, or explains why the game cannot be saved right now.
bool capture_threads(KernelState &kernel, Writer &out, std::string &error);
// A cheap value that changes whenever any thread moved since the capture
std::vector<uint64_t> threads_fingerprint(KernelState &kernel);
// Ids of every thread that has to be replaced on load
std::vector<SceUID> thread_ids(KernelState &kernel);

void capture_objects(KernelState &kernel, MemState &mem, Writer &out);

// Reads the thread records written by capture_threads and recreates the threads (parked). Fills `waiters`.
bool restore_threads(KernelState &kernel, MemState &mem, Reader &in, std::vector<CondWaiter> &waiters, std::string &error);
// Rebuilds the semaphores, mutexes, event flags... as they were. Threads must already exist.
bool restore_objects(KernelState &kernel, MemState &mem, Reader &in, std::string &error);
// Runs the condition variable waiters one at a time so each of them parks on its condition variable again
bool reattach_cond_waiters(KernelState &kernel, MemState &mem, const std::vector<CondWaiter> &waiters, std::string &error);

} // namespace kernel_savestate
