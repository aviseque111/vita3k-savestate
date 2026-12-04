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

// Quick save states.
//
// How the size stays small: the guest address space is 4 GiB, but a game only has a few hundred MiB allocated and a good
// part of that was never written. Only allocated regions are looked at, pages that are all zero cost one bit, and the
// rest is deflated with the fastest miniz level.
//
// How a state is taken: the game is paused, every guest thread is parked outside the JIT, memory/threads/kernel objects are
// copied. How it is restored: all guest threads are replaced, memory and kernel objects are put back, and the threads are
// handed back parked so that closing the pause menu continues the game.
// Host side objects that live inside guest memory (GXM contexts, NGS racks...) are never overwritten, and a state is only
// loaded if every one of those objects that existed when it was saved is still alive.

#include <app/savestate.h>

#include <io/state.h>

#include <display/state.h>
#include <emuenv/state.h>
#include <gxm/functions.h>
#include <gxm/state.h>
#include <kernel/savestate.h>
#include <kernel/state.h>
#include <mem/functions.h>
#include <ngs/state.h>
#include <util/fs.h>
#include <util/log.h>

#include <miniz.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace app::savestate {

namespace {

constexpr uint32_t FILE_MAGIC = 0x53334B56; // "VK3S"
constexpr uint32_t FILE_VERSION = 1;
constexpr uint32_t PAGE_SIZE = 4096;
constexpr uint32_t GROUP_PAGES = 64;
constexpr size_t CHUNK_SIZE = 4 * 1024 * 1024;
constexpr size_t MAX_HEADER_SIZE = 256 * 1024 * 1024;

std::mutex g_busy;

Result fail(std::string message) {
    LOG_WARN("[SAVESTATE] {}", message);
    return { false, std::move(message) };
}

fs::path slot_path(EmuEnvState &emuenv, int slot) {
    return emuenv.cache_path / "savestates" / emuenv.io.title_id / fmt::format("slot{}.v3ks", slot);
}

// Identifies one run of one game: a state can only be loaded into the run that wrote it
uint64_t launch_key(EmuEnvState &emuenv) {
    return static_cast<uint64_t>(emuenv.kernel.start_tick) ^ (static_cast<uint64_t>(emuenv.kernel.base_tick.tick) * 0x9E3779B97F4A7C15ull);
}

struct Region {
    uint32_t page = 0;
    uint32_t pages = 0;
    std::string name;

    uint64_t begin() const { return static_cast<uint64_t>(page); }
    uint64_t end() const { return static_cast<uint64_t>(page) + pages; }
};

std::vector<Region> list_regions(MemState &mem) {
    std::vector<Region> regions;
    const std::lock_guard<std::mutex> lock(mem.generation_mutex);
    const size_t total = mem.allocator.max_offset;
    for (size_t page = 0; page < total;) {
        const AllocMemPage &entry = mem.alloc_table[page];
        if (entry.allocated && entry.size) {
            Region region;
            region.page = static_cast<uint32_t>(page);
            region.pages = entry.size;
            region.name = mem_name(static_cast<Address>(page * PAGE_SIZE), mem);
            regions.push_back(std::move(region));
            page += entry.size;
        } else {
            ++page;
        }
    }
    return regions;
}

struct Span {
    uint64_t begin;
    uint64_t end;
};

using Ranges = std::vector<std::pair<Address, uint32_t>>;

Ranges host_ranges(EmuEnvState &emuenv) {
    Ranges ranges = gxm::host_object_ranges(emuenv);
    const Ranges ngs_ranges = ngs::host_object_ranges(emuenv.ngs);
    ranges.insert(ranges.end(), ngs_ranges.begin(), ngs_ranges.end());
    std::sort(ranges.begin(), ranges.end());
    ranges.erase(std::unique(ranges.begin(), ranges.end()), ranges.end());
    return ranges;
}

std::vector<Span> merge_spans(const Ranges &ranges) {
    std::vector<Span> spans;
    for (const auto &[address, size] : ranges)
        spans.push_back({ address, static_cast<uint64_t>(address) + size });
    std::sort(spans.begin(), spans.end(), [](const Span &a, const Span &b) { return a.begin < b.begin; });
    std::vector<Span> merged;
    for (const Span &span : spans) {
        if (!merged.empty() && span.begin <= merged.back().end)
            merged.back().end = std::max(merged.back().end, span.end);
        else
            merged.push_back(span);
    }
    return merged;
}

bool all_zero(const uint8_t *data, size_t size) {
    const uint64_t *words = reinterpret_cast<const uint64_t *>(data);
    for (size_t i = 0; i < size / sizeof(uint64_t); ++i) {
        if (words[i])
            return false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// compressed chunk stream

class ChunkOut {
public:
    explicit ChunkOut(std::FILE *file)
        : file(file) {
        raw.reserve(CHUNK_SIZE);
    }

    bool put(const void *data, size_t size) {
        const uint8_t *bytes = static_cast<const uint8_t *>(data);
        while (size && ok) {
            const size_t room = CHUNK_SIZE - raw.size();
            const size_t now = std::min(room, size);
            raw.insert(raw.end(), bytes, bytes + now);
            bytes += now;
            size -= now;
            if (raw.size() == CHUNK_SIZE)
                flush();
        }
        return ok;
    }

    bool finish() {
        flush();
        const uint32_t end[2] = { 0, 0 };
        if (ok && std::fwrite(end, sizeof(end), 1, file) != 1)
            ok = false;
        return ok;
    }

    uint64_t raw_total = 0;
    uint64_t packed_total = 0;
    bool ok = true;

private:
    void flush() {
        if (raw.empty() || !ok)
            return;
        mz_ulong packed_size = mz_compressBound(static_cast<mz_ulong>(raw.size()));
        packed.resize(packed_size);
        if (mz_compress2(packed.data(), &packed_size, raw.data(), static_cast<mz_ulong>(raw.size()), MZ_BEST_SPEED) != MZ_OK) {
            ok = false;
            return;
        }
        const uint32_t header[2] = { static_cast<uint32_t>(raw.size()), static_cast<uint32_t>(packed_size) };
        if (std::fwrite(header, sizeof(header), 1, file) != 1 || std::fwrite(packed.data(), 1, packed_size, file) != packed_size)
            ok = false;
        raw_total += raw.size();
        packed_total += packed_size;
        raw.clear();
    }

    std::FILE *file;
    std::vector<uint8_t> raw;
    std::vector<uint8_t> packed;
};

class ChunkIn {
public:
    explicit ChunkIn(std::FILE *file)
        : file(file) {}

    bool get(void *out, size_t size) {
        uint8_t *bytes = static_cast<uint8_t *>(out);
        while (size) {
            if (position == raw.size() && !refill())
                return false;
            const size_t now = std::min(size, raw.size() - position);
            std::memcpy(bytes, raw.data() + position, now);
            position += now;
            bytes += now;
            size -= now;
        }
        return true;
    }

private:
    bool refill() {
        uint32_t header[2];
        if (std::fread(header, sizeof(header), 1, file) != 1 || header[0] == 0 || header[0] > CHUNK_SIZE * 2 || header[1] == 0)
            return false;
        packed.resize(header[1]);
        if (std::fread(packed.data(), 1, header[1], file) != header[1])
            return false;
        raw.resize(header[0]);
        mz_ulong raw_size = header[0];
        if (mz_uncompress(raw.data(), &raw_size, packed.data(), header[1]) != MZ_OK || raw_size != header[0])
            return false;
        position = 0;
        return true;
    }

    std::FILE *file;
    std::vector<uint8_t> raw;
    std::vector<uint8_t> packed;
    size_t position = 0;
};

// ---------------------------------------------------------------------------------------------------------------------
// freezing the game

bool display_idle(EmuEnvState &emuenv) {
    return emuenv.gxm.display_entries_pushed.load() == emuenv.gxm.display_entries_done.load();
}

bool wait_display_idle(EmuEnvState &emuenv, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (!display_idle(emuenv)) {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

// Brings every guest thread to a stop in a place where its state can be copied (or thrown away).
// When this returns true the world is stopped and the caller has to call resume_world() (unless it killed every thread).
// A game is often paused in the middle of drawing a frame (between sceGxmBeginScene and sceGxmEndScene) or while it is
// in a system call that cannot be saved. Then the game is let go for a moment and stopped again at another point, for as
// long as it takes to find a good one (a slow game spends most of its time inside a scene, so this can take a while).
bool freeze(EmuEnvState &emuenv, kernel_savestate::Writer *threads, std::string &error) {
    using Clock = std::chrono::steady_clock;
    constexpr auto total_budget = std::chrono::milliseconds(3500);
    const auto started = Clock::now();
    bool waiting_for_scene = false;

    for (int attempt = 0;; ++attempt) {
        if (attempt > 0) {
            if (Clock::now() - started > total_budget)
                return false; // `error` still says what was wrong the last time
            emuenv.kernel.resume_threads();
            if (waiting_for_scene) {
                // run until the game has left its scene, then stop it again straight away
                const auto limit = Clock::now() + std::chrono::milliseconds(300);
                while (gxm::savestate_scene_open(emuenv) && Clock::now() < limit)
                    std::this_thread::sleep_for(std::chrono::microseconds(300));
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1 + (attempt * 5) % 13));
            }
            emuenv.kernel.pause_threads();
        }
        waiting_for_scene = false;

        if (!wait_display_idle(emuenv, std::chrono::milliseconds(400))) {
            error = "The game is still presenting a frame. Try again in a moment.";
            continue;
        }

        const int not_parked = emuenv.kernel.stop_world(0, std::chrono::milliseconds(800));
        if (not_parked != 0) {
            emuenv.kernel.resume_world();
            error = "The game did not stop in time. Try again in a moment.";
            continue;
        }

        if (!emuenv.gxm.deferred_contexts.empty()) {
            emuenv.kernel.resume_world();
            error = "This game uses deferred graphics contexts, which save states do not support.";
            return false;
        }
        if (gxm::savestate_scene_open(emuenv)) {
            emuenv.kernel.resume_world();
            error = "The game is in the middle of drawing a frame. Try again in a moment.";
            waiting_for_scene = true;
            continue;
        }
        if (!display_idle(emuenv)) {
            emuenv.kernel.resume_world();
            error = "The game is still presenting a frame. Try again in a moment.";
            continue;
        }

        if (threads) {
            kernel_savestate::Writer captured;
            if (!kernel_savestate::capture_threads(emuenv.kernel, captured, error)) {
                emuenv.kernel.resume_world();
                continue;
            }
            *threads = std::move(captured);
        }
        error.clear();
        return true;
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// memory

bool write_memory(EmuEnvState &emuenv, ChunkOut &out, const std::vector<Region> &regions, std::string &error) {
    MemState &mem = emuenv.mem;
    std::vector<uint8_t> group(static_cast<size_t>(GROUP_PAGES) * PAGE_SIZE);
    std::vector<uint8_t> packed;
    packed.reserve(group.size() + sizeof(uint64_t));

    for (const Region &region : regions) {
        for (uint32_t first = 0; first < region.pages; first += GROUP_PAGES) {
            const uint32_t count = std::min<uint32_t>(GROUP_PAGES, region.pages - first);
            const Address address = static_cast<Address>((static_cast<uint64_t>(region.page) + first) * PAGE_SIZE);
            memcpy_from_guest(mem, group.data(), address, static_cast<size_t>(count) * PAGE_SIZE);

            uint64_t mask = 0;
            packed.clear();
            packed.resize(sizeof(uint64_t));
            for (uint32_t i = 0; i < count; ++i) {
                const uint8_t *page = group.data() + static_cast<size_t>(i) * PAGE_SIZE;
                if (!all_zero(page, PAGE_SIZE)) {
                    mask |= uint64_t(1) << i;
                    packed.insert(packed.end(), page, page + PAGE_SIZE);
                }
            }
            std::memcpy(packed.data(), &mask, sizeof(mask));
            if (!out.put(packed.data(), packed.size())) {
                error = "Could not write the save state file (is the storage full?).";
                return false;
            }
        }
    }
    return true;
}

// Writes one page of saved data into guest memory, leaving out the bytes that belong to live host objects
void write_page(MemState &mem, Address address, const uint8_t *data, const std::vector<Span> &skip) {
    const uint64_t begin = address;
    const uint64_t end = begin + PAGE_SIZE;
    auto it = std::upper_bound(skip.begin(), skip.end(), begin, [](uint64_t value, const Span &span) { return value < span.end; });
    if (it == skip.end() || it->begin >= end) {
        memcpy_to_guest(mem, address, data, PAGE_SIZE);
        return;
    }
    uint64_t cursor = begin;
    for (; it != skip.end() && it->begin < end; ++it) {
        if (it->begin > cursor)
            memcpy_to_guest(mem, static_cast<Address>(cursor), data + (cursor - begin), static_cast<size_t>(it->begin - cursor));
        cursor = std::max(cursor, it->end);
    }
    if (cursor < end)
        memcpy_to_guest(mem, static_cast<Address>(cursor), data + (cursor - begin), static_cast<size_t>(end - cursor));
}

bool read_memory(EmuEnvState &emuenv, ChunkIn &in, const std::vector<Region> &regions, const std::vector<Span> &skip, std::string &error) {
    MemState &mem = emuenv.mem;
    std::vector<uint8_t> incoming(static_cast<size_t>(GROUP_PAGES) * PAGE_SIZE);
    std::vector<uint8_t> current(incoming.size());

    for (const Region &region : regions) {
        for (uint32_t first = 0; first < region.pages; first += GROUP_PAGES) {
            const uint32_t count = std::min<uint32_t>(GROUP_PAGES, region.pages - first);
            const Address address = static_cast<Address>((static_cast<uint64_t>(region.page) + first) * PAGE_SIZE);

            uint64_t mask = 0;
            if (!in.get(&mask, sizeof(mask))) {
                error = "The save state file is damaged (memory data ends too early).";
                return false;
            }
            std::fill(incoming.begin(), incoming.begin() + static_cast<size_t>(count) * PAGE_SIZE, 0);
            for (uint32_t i = 0; i < count; ++i) {
                if ((mask >> i) & 1) {
                    if (!in.get(incoming.data() + static_cast<size_t>(i) * PAGE_SIZE, PAGE_SIZE)) {
                        error = "The save state file is damaged (memory data ends too early).";
                        return false;
                    }
                }
            }

            memcpy_from_guest(mem, current.data(), address, static_cast<size_t>(count) * PAGE_SIZE);
            for (uint32_t i = 0; i < count; ++i) {
                const size_t offset = static_cast<size_t>(i) * PAGE_SIZE;
                // pages that did not change are not touched at all (no needless commits, no texture invalidation)
                if (std::memcmp(incoming.data() + offset, current.data() + offset, PAGE_SIZE) == 0)
                    continue;
                write_page(mem, static_cast<Address>(address + offset), incoming.data() + offset, skip);
            }
        }
    }
    return true;
}

// Makes the allocation table contain every saved region (and nothing that is in their way).
// Allocations made by the game after the save are left alone unless they overlap a saved region: the game forgets them
// anyway when its memory is put back, but other parts of the emulator may still own them.
bool reconcile_regions(MemState &mem, const std::vector<Region> &saved, const std::vector<Address> &released_blocks, std::string &error) {
    const std::vector<Region> now = list_regions(mem);

    const auto find_saved_identical = [&saved](const Region &region) {
        return std::any_of(saved.begin(), saved.end(), [&region](const Region &s) { return s.page == region.page && s.pages == region.pages; });
    };
    const auto overlaps_saved = [&saved](const Region &region) {
        return std::any_of(saved.begin(), saved.end(), [&region](const Region &s) { return s.begin() < region.end() && region.begin() < s.end(); });
    };

    std::vector<uint32_t> released_pages;
    for (const Address block : released_blocks)
        released_pages.push_back(block / PAGE_SIZE);
    std::sort(released_pages.begin(), released_pages.end());

    for (const Region &region : now) {
        if (find_saved_identical(region))
            continue;
        const bool thread_block = std::binary_search(released_pages.begin(), released_pages.end(), region.page);
        if (thread_block || overlaps_saved(region))
            free(mem, static_cast<Address>(static_cast<uint64_t>(region.page) * PAGE_SIZE));
    }

    const std::vector<Region> after = list_regions(mem);
    for (const Region &region : saved) {
        const bool present = std::any_of(after.begin(), after.end(), [&region](const Region &r) { return r.page == region.page && r.pages == region.pages; });
        if (present)
            continue;
        const Address address = static_cast<Address>(static_cast<uint64_t>(region.page) * PAGE_SIZE);
        if (!try_alloc_at(mem, address, static_cast<uint32_t>(region.pages * static_cast<uint64_t>(PAGE_SIZE)), region.name.c_str())) {
            error = fmt::format("Could not bring back the memory block \"{}\" at 0x{:08X}.", region.name, address);
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// files

struct SavedFile {
    SceUID fd = 0;
    std::string vita_loc;
    int64_t position = 0;
};

std::vector<SavedFile> capture_files(EmuEnvState &emuenv) {
    std::vector<SavedFile> files;
    const std::lock_guard<std::mutex> lock(emuenv.io.file_mutex);
    for (const auto &[fd, stats] : emuenv.io.std_files) {
        SavedFile file;
        file.fd = fd;
        file.vita_loc = stats.get_vita_loc();
        file.position = static_cast<int64_t>(stats.tell());
        files.push_back(std::move(file));
    }
    return files;
}

// Every file that was open when the state was saved has to be open now, otherwise the game would read from nothing
bool check_files(EmuEnvState &emuenv, const std::vector<SavedFile> &files, std::string &error) {
    const std::lock_guard<std::mutex> lock(emuenv.io.file_mutex);
    for (const SavedFile &file : files) {
        const auto it = emuenv.io.std_files.find(file.fd);
        if (it == emuenv.io.std_files.end() || file.vita_loc != it->second.get_vita_loc()) {
            error = fmt::format("The file \"{}\" that was open when this state was saved is not open any more, so the state cannot be loaded now.", file.vita_loc);
            return false;
        }
    }
    return true;
}

void restore_file_positions(EmuEnvState &emuenv, const std::vector<SavedFile> &files) {
    const std::lock_guard<std::mutex> lock(emuenv.io.file_mutex);
    for (const SavedFile &file : files) {
        const auto it = emuenv.io.std_files.find(file.fd);
        if (it != emuenv.io.std_files.end())
            it->second.seek(static_cast<SceOff>(file.position), SCE_SEEK_SET);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// file header

struct Header {
    uint64_t key = 0;
    std::string title_id;
    int64_t unix_time = 0;
    std::vector<Region> regions;
    Ranges host_objects;
    std::vector<SavedFile> files;
    std::vector<uint8_t> threads;
    std::vector<uint8_t> objects;
};

void write_header(kernel_savestate::Writer &w, const Header &header) {
    w.pod<uint64_t>(header.key);
    w.str(header.title_id);
    w.pod<int64_t>(header.unix_time);
    w.pod<uint32_t>(static_cast<uint32_t>(header.regions.size()));
    for (const Region &region : header.regions) {
        w.pod<uint32_t>(region.page);
        w.pod<uint32_t>(region.pages);
        w.str(region.name);
    }
    w.pod<uint32_t>(static_cast<uint32_t>(header.host_objects.size()));
    for (const auto &[address, size] : header.host_objects) {
        w.pod<Address>(address);
        w.pod<uint32_t>(size);
    }
    w.pod<uint32_t>(static_cast<uint32_t>(header.files.size()));
    for (const SavedFile &file : header.files) {
        w.pod<SceUID>(file.fd);
        w.str(file.vita_loc);
        w.pod<int64_t>(file.position);
    }
    w.pod<uint32_t>(static_cast<uint32_t>(header.threads.size()));
    w.buffer.insert(w.buffer.end(), header.threads.begin(), header.threads.end());
    w.pod<uint32_t>(static_cast<uint32_t>(header.objects.size()));
    w.buffer.insert(w.buffer.end(), header.objects.begin(), header.objects.end());
}

bool read_header(kernel_savestate::Reader &r, Header &header) {
    header.key = r.pod<uint64_t>();
    header.title_id = r.str();
    header.unix_time = r.pod<int64_t>();
    const uint32_t region_count = r.pod<uint32_t>();
    for (uint32_t i = 0; i < region_count && r.ok; ++i) {
        Region region;
        region.page = r.pod<uint32_t>();
        region.pages = r.pod<uint32_t>();
        region.name = r.str();
        header.regions.push_back(std::move(region));
    }
    const uint32_t object_count = r.pod<uint32_t>();
    for (uint32_t i = 0; i < object_count && r.ok; ++i) {
        const Address address = r.pod<Address>();
        const uint32_t size = r.pod<uint32_t>();
        header.host_objects.emplace_back(address, size);
    }
    const uint32_t file_count = r.pod<uint32_t>();
    for (uint32_t i = 0; i < file_count && r.ok; ++i) {
        SavedFile file;
        file.fd = r.pod<SceUID>();
        file.vita_loc = r.str();
        file.position = r.pod<int64_t>();
        header.files.push_back(std::move(file));
    }
    const auto read_blob = [&r](std::vector<uint8_t> &blob) {
        const uint32_t size = r.pod<uint32_t>();
        blob.resize(r.ok ? size : 0);
        for (uint32_t i = 0; i < size && r.ok; ++i)
            blob[i] = r.pod<uint8_t>();
    };
    read_blob(header.threads);
    read_blob(header.objects);
    return r.ok;
}

// Reads the magic, version and header size and returns the header bytes
bool read_header_bytes(std::FILE *file, std::vector<uint8_t> &bytes) {
    uint32_t prefix[3];
    if (std::fread(prefix, sizeof(prefix), 1, file) != 1 || prefix[0] != FILE_MAGIC || prefix[1] != FILE_VERSION || prefix[2] > MAX_HEADER_SIZE)
        return false;
    bytes.resize(prefix[2]);
    return std::fread(bytes.data(), 1, bytes.size(), file) == bytes.size();
}

struct FileCloser {
    void operator()(std::FILE *file) const {
        if (file)
            std::fclose(file);
    }
};
using FilePtr = std::unique_ptr<std::FILE, FileCloser>;

FilePtr open_file(const fs::path &path, const char *mode) {
    return FilePtr(std::fopen(path.string().c_str(), mode));
}

bool is_slot_valid(int slot) {
    return slot >= 1 && slot <= SLOT_COUNT;
}

} // namespace

// ---------------------------------------------------------------------------------------------------------------------

Result save(EmuEnvState &emuenv, int slot) {
    if (!is_slot_valid(slot))
        return fail("This save slot does not exist.");
    std::unique_lock<std::mutex> busy(g_busy, std::try_to_lock);
    if (!busy.owns_lock())
        return fail("Another save or load is running.");
    if (!emuenv.kernel.is_threads_paused())
        return fail("Open the pause menu first: a state can only be saved while the game is paused.");
    if (emuenv.io.title_id.empty())
        return fail("No game is running.");

    const auto started = std::chrono::steady_clock::now();

    Header header;
    header.key = launch_key(emuenv);
    header.title_id = emuenv.io.title_id;
    header.unix_time = static_cast<int64_t>(std::time(nullptr));

    std::string error;
    kernel_savestate::Writer threads;
    if (!freeze(emuenv, &threads, error))
        return fail(error);

    // the world is stopped from here on
    struct Unfreeze {
        KernelState &kernel;
        ~Unfreeze() { kernel.resume_world(); }
    } unfreeze{ emuenv.kernel };

    const fs::path final_path = slot_path(emuenv, slot);
    const fs::path temp_path = final_path.string() + ".tmp";
    boost::system::error_code ec;
    fs::create_directories(final_path.parent_path(), ec);

    kernel_savestate::Writer head;
    uint64_t raw_bytes = 0;
    uint64_t packed_bytes = 0;

    // Writing the memory takes a while, and a thread that sleeps with a timeout can wake up and run on to the next
    // stopping point in that time. When that happens, everything is copied again while the world stays stopped: the
    // threads that woke are parked now and cannot change anything anymore, only the ones still sleeping can.
    constexpr int MAX_ROUNDS = 8;
    for (int round = 0;; ++round) {
        if (round > 0) {
            if (round >= MAX_ROUNDS)
                return fail("The game moved while the state was being saved. Try again.");
            if (emuenv.kernel.stop_world(0, std::chrono::milliseconds(800)) != 0)
                return fail("The game did not stop in time. Try again in a moment.");
            threads = kernel_savestate::Writer();
            if (!kernel_savestate::capture_threads(emuenv.kernel, threads, error))
                return fail(error);
        }

        const std::vector<uint64_t> before = kernel_savestate::threads_fingerprint(emuenv.kernel);

        kernel_savestate::Writer objects;
        kernel_savestate::capture_objects(emuenv.kernel, emuenv.mem, objects);

        header.threads = std::move(threads.buffer);
        header.objects = std::move(objects.buffer);
        header.regions = list_regions(emuenv.mem);
        header.host_objects = host_ranges(emuenv);
        header.files = capture_files(emuenv);

        FilePtr file = open_file(temp_path, "wb");
        if (!file)
            return fail("Could not create the save state file.");

        head = kernel_savestate::Writer();
        write_header(head, header);
        const uint32_t prefix[3] = { FILE_MAGIC, FILE_VERSION, static_cast<uint32_t>(head.buffer.size()) };
        if (std::fwrite(prefix, sizeof(prefix), 1, file.get()) != 1 || std::fwrite(head.buffer.data(), 1, head.buffer.size(), file.get()) != head.buffer.size()) {
            file.reset();
            fs::remove(temp_path, ec);
            return fail("Could not write the save state file (is the storage full?).");
        }

        ChunkOut out(file.get());
        if (!write_memory(emuenv, out, header.regions, error) || !out.finish()) {
            file.reset();
            fs::remove(temp_path, ec);
            return fail(error.empty() ? "Could not write the save state file (is the storage full?)." : error);
        }
        raw_bytes = out.raw_total;
        packed_bytes = out.packed_total;
        if (std::fflush(file.get()) != 0) {
            file.reset();
            fs::remove(temp_path, ec);
            return fail("Could not write the save state file (is the storage full?).");
        }
        file.reset();

        if (kernel_savestate::threads_fingerprint(emuenv.kernel) == before)
            break;
        fs::remove(temp_path, ec);
    }

    fs::remove(final_path, ec);
    fs::rename(temp_path, final_path, ec);
    if (ec) {
        fs::remove(temp_path, ec);
        return fail("Could not store the save state file.");
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    const double megabytes = static_cast<double>(packed_bytes + head.buffer.size()) / (1024.0 * 1024.0);
    LOG_INFO("[SAVESTATE] saved slot {}: {} regions, {:.1f} MiB of memory data packed to {:.1f} MiB in {} ms", slot, header.regions.size(),
        static_cast<double>(raw_bytes) / (1024.0 * 1024.0), megabytes, elapsed);
    return { true, fmt::format("Saved to slot {} ({:.1f} MB)", slot, megabytes) };
}

Result load(EmuEnvState &emuenv, int slot) {
    if (!is_slot_valid(slot))
        return fail("This save slot does not exist.");
    std::unique_lock<std::mutex> busy(g_busy, std::try_to_lock);
    if (!busy.owns_lock())
        return fail("Another save or load is running.");
    if (!emuenv.kernel.is_threads_paused())
        return fail("Open the pause menu first: a state can only be loaded while the game is paused.");
    if (emuenv.io.title_id.empty())
        return fail("No game is running.");

    const auto started = std::chrono::steady_clock::now();

    FilePtr file = open_file(slot_path(emuenv, slot), "rb");
    if (!file)
        return fail("This slot is empty.");

    std::vector<uint8_t> head_bytes;
    if (!read_header_bytes(file.get(), head_bytes))
        return fail("This save state file is damaged or was made by another version.");
    Header header;
    {
        kernel_savestate::Reader reader(head_bytes.data(), head_bytes.size());
        if (!read_header(reader, header))
            return fail("This save state file is damaged.");
    }
    if (header.title_id != emuenv.io.title_id)
        return fail("This state belongs to another game.");
    if (header.key != launch_key(emuenv))
        return fail("This state was saved in an earlier run of the game. States only work until the game is closed.");

    std::string error;
    {
        // Objects created after the save are simply left alone, but everything that existed then has to be alive now
        const Ranges current = host_ranges(emuenv);
        if (!std::includes(current.begin(), current.end(), header.host_objects.begin(), header.host_objects.end()))
            return fail("The game destroyed graphics or audio objects that existed when this state was saved (for example by loading a new level), so it cannot be loaded now.");
    }
    if (!check_files(emuenv, header.files, error))
        return fail(error);

    if (!freeze(emuenv, nullptr, error))
        return fail(error);

    // ------------------------------------------------------------------------------------------------
    // nothing was changed yet; from the next step on the game is modified and a failure leaves it broken
    gxm::savestate_quiesce(emuenv);

    const std::vector<Span> skip = merge_spans(host_ranges(emuenv));
    std::vector<Address> released_blocks;
    if (!emuenv.kernel.savestate_kill_threads(kernel_savestate::thread_ids(emuenv.kernel), std::chrono::milliseconds(8000), released_blocks)) {
        emuenv.kernel.resume_world();
        return fail("The game's threads did not stop, nothing was loaded. Try again.");
    }

    const auto broken = [&emuenv](const std::string &what) {
        return fail(fmt::format("Loading failed half way: {} The game is in an undefined state, please restart it.", what));
    };

    if (!reconcile_regions(emuenv.mem, header.regions, released_blocks, error))
        return broken(error);

    ChunkIn in(file.get());
    if (!read_memory(emuenv, in, header.regions, skip, error))
        return broken(error);

    std::vector<kernel_savestate::CondWaiter> waiters;
    {
        kernel_savestate::Reader reader(header.threads.data(), header.threads.size());
        if (!kernel_savestate::restore_threads(emuenv.kernel, emuenv.mem, reader, waiters, error))
            return broken(error);
    }
    {
        kernel_savestate::Reader reader(header.objects.data(), header.objects.size());
        if (!kernel_savestate::restore_objects(emuenv.kernel, emuenv.mem, reader, error))
            return broken(error);
    }

    restore_file_positions(emuenv, header.files);

    {
        // nobody is waiting for a vblank any more: those threads were replaced and call the wait again
        const std::lock_guard<std::mutex> lock(emuenv.display.mutex);
        emuenv.display.vblank_wait_infos.clear();
    }

    if (!kernel_savestate::reattach_cond_waiters(emuenv.kernel, emuenv.mem, waiters, error))
        return broken(error);

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    LOG_INFO("[SAVESTATE] loaded slot {} in {} ms", slot, elapsed);
    return { true, fmt::format("Loaded slot {}", slot) };
}

SlotInfo slot_info(EmuEnvState &emuenv, int slot) {
    SlotInfo info;
    if (!is_slot_valid(slot) || emuenv.io.title_id.empty())
        return info;

    const fs::path path = slot_path(emuenv, slot);
    boost::system::error_code ec;
    if (!fs::exists(path, ec))
        return info;

    info.exists = true;
    info.bytes = static_cast<uint64_t>(fs::file_size(path, ec));

    FilePtr file = open_file(path, "rb");
    if (!file)
        return info;
    uint32_t prefix[3];
    if (std::fread(prefix, sizeof(prefix), 1, file.get()) != 1 || prefix[0] != FILE_MAGIC || prefix[1] != FILE_VERSION)
        return info;
    // key, title id and time are at the very start of the header
    std::vector<uint8_t> bytes(std::min<size_t>(prefix[2], 512));
    bytes.resize(std::fread(bytes.data(), 1, bytes.size(), file.get()));
    kernel_savestate::Reader reader(bytes.data(), bytes.size());
    const uint64_t key = reader.pod<uint64_t>();
    const std::string title = reader.str();
    info.saved_unix_time = reader.pod<int64_t>();
    info.loadable = reader.ok && key == launch_key(emuenv) && title == emuenv.io.title_id;
    return info;
}

} // namespace app::savestate
