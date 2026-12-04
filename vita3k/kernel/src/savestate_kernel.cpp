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

// Kernel side of the save states.
//
// A guest thread that is blocked in a system call cannot simply be copied: the host thread is sitting inside the HLE
// function with a C++ stack nobody can serialise. Instead the thread is saved as "about to make the call again": the
// program counter is moved back onto the `svc` of the import stub, the arguments are still in r0-r3, and the kernel
// object it was waiting on keeps no trace of it. When the state is loaded the call is simply executed again and the
// thread blocks on the (restored) object like before. Only calls known to be safe to repeat are accepted.

#include <kernel/savestate.h>

#include <cpu/functions.h>
#include <kernel/state.h>
#include <kernel/thread/thread_data_queue.h>
#include <mem/functions.h>
#include <nids/functions.h>
#include <util/log.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <set>
#include <thread>

namespace kernel_savestate {

namespace {

// Blocking system calls that give the same result when they are executed a second time.
// (names are compared without leading underscores)
const char *const REPEATABLE_WAITS[] = {
    "sceKernelWaitSema", "sceKernelWaitSemaCB",
    "sceKernelLockMutex", "sceKernelLockMutexCB",
    "sceKernelLockLwMutex", "sceKernelLockLwMutexCB",
    "sceKernelLockReadRWLock", "sceKernelLockReadRWLockCB",
    "sceKernelLockWriteRWLock", "sceKernelLockWriteRWLockCB",
    "sceKernelWaitEventFlag", "sceKernelWaitEventFlagCB",
    "sceKernelWaitEvent", "sceKernelWaitEventCB",
    "sceKernelWaitMultipleEvents", "sceKernelWaitMultipleEventsCB",
    "sceKernelDelayThread", "sceKernelDelayThreadCB",
    "sceDisplayWaitVblankStart", "sceDisplayWaitVblankStartCB",
    "sceDisplayWaitVblankStartMulti", "sceDisplayWaitVblankStartMultiCB",
    "sceDisplayWaitSetFrameBuf", "sceDisplayWaitSetFrameBufCB",
    "sceDisplayWaitSetFrameBufMulti", "sceDisplayWaitSetFrameBufMultiCB",
    "sceAudioOutOutput",
    // message pipes (the pipes themselves are saved too, see capture_objects)
    "sceKernelReceiveMsgPipe", "sceKernelReceiveMsgPipeCB",
    "sceKernelSendMsgPipe", "sceKernelSendMsgPipeCB",
    // the threads are created again when a state is loaded, so there is no signal or waiter list left over from before
    "sceKernelWaitSignal", "sceKernelWaitSignalCB",
    "sceKernelWaitThreadEnd", "sceKernelWaitThreadEndCB",
};

// Waits on a condition variable: also repeatable, but the mutex has to be owned again for the repeat
const char *const COND_WAITS[] = {
    "sceKernelWaitCond", "sceKernelWaitCondCB",
    "sceKernelWaitLwCond", "sceKernelWaitLwCondCB",
};

std::string strip_underscores(const char *name) {
    while (*name == '_')
        ++name;
    return name;
}

template <size_t N>
bool listed(const char *const (&list)[N], const std::string &name) {
    for (const char *entry : list) {
        if (name == entry)
            return true;
    }
    return false;
}

std::string safe_name(const char *name) {
    return std::string(name, strnlen(name, KERNELOBJECT_MAX_NAME_LENGTH));
}

void copy_name(char (&dest)[KERNELOBJECT_MAX_NAME_LENGTH + 1], const std::string &name) {
    std::memset(dest, 0, sizeof(dest));
    std::strncpy(dest, name.c_str(), KERNELOBJECT_MAX_NAME_LENGTH);
}

WaitingThreadQueuePtr make_queue(uint32_t attr) {
    if (attr & SCE_KERNEL_ATTR_TH_PRIO)
        return std::make_unique<PriorityThreadDataQueue<WaitingThreadData>>();
    return std::make_unique<FIFOThreadDataQueue<WaitingThreadData>>();
}

void clear_queue(const WaitingThreadQueuePtr &queue) {
    if (!queue)
        return;
    while (!queue->empty())
        queue->pop();
}

} // namespace

std::vector<SceUID> thread_ids(KernelState &kernel) {
    const std::lock_guard<std::mutex> lock(kernel.mutex);
    std::vector<SceUID> ids;
    ids.reserve(kernel.threads.size());
    for (const auto &[id, thread] : kernel.threads)
        ids.push_back(id);
    return ids;
}

std::vector<uint64_t> threads_fingerprint(KernelState &kernel) {
    std::vector<ThreadStatePtr> list;
    {
        const std::lock_guard<std::mutex> lock(kernel.mutex);
        for (const auto &[id, thread] : kernel.threads)
            list.push_back(thread);
    }
    std::vector<uint64_t> result;
    for (const auto &thread : list) {
        SaveStateThreadView view;
        thread->savestate_view(view);
        result.push_back(static_cast<uint64_t>(thread->id));
        result.push_back(static_cast<uint64_t>(view.status));
        result.push_back(view.hle_enters);
        result.push_back(view.hle_returns);
        result.push_back(view.wait_seq);
        result.push_back(view.ctx.get_pc());
    }
    return result;
}

bool capture_threads(KernelState &kernel, Writer &out, std::string &error) {
    std::vector<ThreadStatePtr> list;
    {
        const std::lock_guard<std::mutex> lock(kernel.mutex);
        for (const auto &[id, thread] : kernel.threads)
            list.push_back(thread);
    }

    Writer body;
    uint32_t count = 0;
    for (const auto &thread : list) {
        SaveStateThreadView view;
        thread->savestate_view(view);

        const std::string who = fmt::format("\"{}\"", thread->name);
        if (view.delete_requested || (view.exit_requested && view.status != ThreadStatus::dormant) || view.stopped_for_process_exit) {
            error = fmt::format("Thread {} is shutting down. Try again in a moment.", who);
            return false;
        }

        const bool dormant = view.status == ThreadStatus::dormant;
        CPUContext ctx = view.ctx;
        SceUID cond_uid = 0;
        SceUID mutex_uid = 0;

        if (!dormant) {
            if (view.call_level != 1) {
                error = fmt::format("Thread {} is inside a callback. Try again in a moment.", who);
                return false;
            }
            if (view.status == ThreadStatus::run) {
                error = fmt::format("Thread {} did not stop in time. Try again.", who);
                return false;
            }
            if (view.status == ThreadStatus::wait) {
                if (!view.inside_hle) {
                    error = fmt::format("Thread {} is in an unknown wait. Try again in a moment.", who);
                    return false;
                }
                const char *raw_name = import_name(view.last_import_nid);
                const std::string name = strip_underscores(raw_name);
                const bool is_cond = listed(COND_WAITS, name);
                if (!is_cond && !listed(REPEATABLE_WAITS, name)) {
                    error = fmt::format("Thread {} is waiting in {}, which cannot be saved yet. Try again at another moment.", who, name);
                    return false;
                }
                if (is_cond) {
                    if (!view.wait_prim_kind || std::strcmp(view.wait_prim_kind, "cond") != 0) {
                        error = fmt::format("Thread {} waits on a condition variable that could not be identified.", who);
                        return false;
                    }
                    cond_uid = view.wait_prim_uid;
                    mutex_uid = static_cast<SceUID>(view.wait_extra);
                    const std::lock_guard<std::mutex> lock(kernel.mutex);
                    MutexPtr mutex;
                    if (const auto it = kernel.mutexes.find(mutex_uid); it != kernel.mutexes.end())
                        mutex = it->second;
                    else if (const auto lw = kernel.lwmutexes.find(mutex_uid); lw != kernel.lwmutexes.end())
                        mutex = lw->second;
                    if (!mutex) {
                        error = fmt::format("The condition variable of thread {} has no mutex.", who);
                        return false;
                    }
                    if (mutex->lock_count != 0 || mutex->owner_id != 0) {
                        error = fmt::format("The mutex of thread {} is locked right now. Try again in a moment.", who);
                        return false;
                    }
                }
                // run the system call again on load
                ctx.cpu_registers[15] -= 4;
            } else {
                // parked between two instructions
                if (view.inside_hle) {
                    error = fmt::format("Thread {} is inside a system call. Try again in a moment.", who);
                    return false;
                }
            }
        }

        body.pod<SceUID>(thread->id);
        body.str(thread->name);
        body.pod<Address>(thread->entry_point);
        body.pod<int32_t>(thread->priority);
        body.pod<SceInt32>(thread->affinity_mask);
        body.pod<int32_t>(thread->stack_size);
        body.pod<Address>(thread->stack.get());
        body.pod<Address>(thread->tls.get());
        body.pod<uint32_t>(view.tpidruro);
        body.pod<CPUContext>(ctx);
        body.pod<CPUContext>(view.init_ctx);
        body.pod<uint32_t>(view.returned_value);
        body.pod<uint8_t>(dormant ? 1 : 0);
        body.pod<SceUID>(cond_uid);
        body.pod<SceUID>(mutex_uid);
        ++count;
    }

    out.pod<uint32_t>(count);
    out.buffer.insert(out.buffer.end(), body.buffer.begin(), body.buffer.end());
    return true;
}

void capture_objects(KernelState &kernel, MemState &mem, Writer &out) {
    (void)mem;
    const std::lock_guard<std::mutex> lock(kernel.mutex);

    out.pod<uint32_t>(static_cast<uint32_t>(kernel.loaded_modules.size()));
    for (const auto &[uid, module] : kernel.loaded_modules)
        out.pod<SceUID>(uid);

    out.pod<uint32_t>(static_cast<uint32_t>(kernel.semaphores.size()));
    for (const auto &[uid, sema] : kernel.semaphores) {
        out.pod<SceUID>(uid);
        out.pod<uint32_t>(sema->attr);
        out.str(safe_name(sema->name));
        out.pod<int32_t>(sema->max);
        out.pod<int32_t>(sema->val);
        out.pod<int32_t>(sema->init_val);
    }

    const auto write_mutexes = [&out](const MutexPtrs &mutexes) {
        out.pod<uint32_t>(static_cast<uint32_t>(mutexes.size()));
        for (const auto &[uid, mutex] : mutexes) {
            out.pod<SceUID>(uid);
            out.pod<uint32_t>(mutex->attr);
            out.str(safe_name(mutex->name));
            out.pod<int32_t>(mutex->init_count);
            out.pod<int32_t>(mutex->lock_count);
            out.pod<SceUID>(mutex->owner_id);
            out.pod<Address>(mutex->workarea.address());
        }
    };
    write_mutexes(kernel.mutexes);
    write_mutexes(kernel.lwmutexes);

    out.pod<uint32_t>(static_cast<uint32_t>(kernel.eventflags.size()));
    for (const auto &[uid, evf] : kernel.eventflags) {
        out.pod<SceUID>(uid);
        out.pod<uint32_t>(evf->attr);
        out.str(safe_name(evf->name));
        out.pod<int32_t>(evf->flags);
    }

    out.pod<uint32_t>(static_cast<uint32_t>(kernel.simple_events.size()));
    for (const auto &[uid, event] : kernel.simple_events) {
        out.pod<SceUID>(uid);
        out.pod<uint32_t>(event->attr);
        out.str(safe_name(event->name));
        out.pod<uint32_t>(event->pattern);
        out.pod<uint64_t>(event->last_user_data);
        out.pod<uint8_t>(event->auto_reset ? 1 : 0);
        out.pod<uint8_t>(event->cb_wakeup_only ? 1 : 0);
    }

    out.pod<uint32_t>(static_cast<uint32_t>(kernel.rwlocks.size()));
    for (const auto &[uid, rwlock] : kernel.rwlocks) {
        out.pod<SceUID>(uid);
        out.pod<uint32_t>(rwlock->attr);
        out.str(safe_name(rwlock->name));
        out.pod<SceUID>(rwlock->writer ? rwlock->writer->id : 0);
        out.pod<int32_t>(rwlock->lock_count);
        out.pod<uint32_t>(static_cast<uint32_t>(rwlock->read_holds.size()));
        for (const auto &[thread_id, holds] : rwlock->read_holds) {
            out.pod<SceUID>(thread_id);
            out.pod<int32_t>(holds);
        }
    }

    const auto write_condvars = [&out](const CondvarPtrs &condvars) {
        out.pod<uint32_t>(static_cast<uint32_t>(condvars.size()));
        for (const auto &[uid, cond] : condvars) {
            out.pod<SceUID>(uid);
            out.pod<uint32_t>(cond->attr);
            out.str(safe_name(cond->name));
            out.pod<SceUID>(cond->associated_mutex ? cond->associated_mutex->uid : 0);
        }
    };
    write_condvars(kernel.condvars);
    write_condvars(kernel.lwcondvars);

    // message pipes: the bytes that are still inside are part of the state (the world is stopped, nobody is using them)
    out.pod<uint32_t>(static_cast<uint32_t>(kernel.msgpipes.size()));
    for (const auto &[uid, pipe] : kernel.msgpipes) {
        out.pod<SceUID>(uid);
        out.pod<uint32_t>(pipe->attr);
        out.str(safe_name(pipe->name));
        const uint32_t capacity = static_cast<uint32_t>(pipe->data_buffer.Capacity());
        const uint32_t used = static_cast<uint32_t>(pipe->data_buffer.Used());
        out.pod<uint32_t>(capacity);
        out.pod<uint32_t>(used);
        std::vector<char> data(used);
        if (used != 0)
            pipe->data_buffer.Peek(data.data(), used);
        out.buffer.insert(out.buffer.end(), data.begin(), data.end());
    }
}

bool restore_threads(KernelState &kernel, MemState &mem, Reader &in, std::vector<CondWaiter> &waiters, std::string &error) {
    const uint32_t count = in.pod<uint32_t>();
    for (uint32_t i = 0; i < count && in.ok; ++i) {
        const SceUID id = in.pod<SceUID>();
        const std::string name = in.str();
        const Address entry_point = in.pod<Address>();
        const int32_t priority = in.pod<int32_t>();
        const SceInt32 affinity = in.pod<SceInt32>();
        const int32_t stack_size = in.pod<int32_t>();
        const Address stack = in.pod<Address>();
        const Address tls = in.pod<Address>();
        const uint32_t tpidruro = in.pod<uint32_t>();
        const CPUContext ctx = in.pod<CPUContext>();
        const CPUContext init_ctx = in.pod<CPUContext>();
        const uint32_t returned_value = in.pod<uint32_t>();
        const bool dormant = in.pod<uint8_t>() != 0;
        const SceUID cond_uid = in.pod<SceUID>();
        const SceUID mutex_uid = in.pod<SceUID>();
        if (!in.ok)
            break;

        const ThreadStatePtr thread = kernel.savestate_restore_thread(mem, id, name.c_str(), entry_point, priority, affinity, stack_size, stack, tls, tpidruro, ctx, init_ctx, returned_value, dormant);
        if (!thread) {
            error = fmt::format("Could not recreate thread \"{}\".", name);
            return false;
        }
        if (cond_uid != 0)
            waiters.push_back({ id, cond_uid, mutex_uid });
    }
    if (!in.ok) {
        error = "The thread data of the save state is damaged.";
        return false;
    }
    return true;
}

namespace {

struct SemaRecord {
    SceUID uid;
    uint32_t attr;
    std::string name;
    int32_t max, val, init_val;
};
struct MutexRecord {
    SceUID uid;
    uint32_t attr;
    std::string name;
    int32_t init_count, lock_count;
    SceUID owner_id;
    Address workarea;
};
struct EvfRecord {
    SceUID uid;
    uint32_t attr;
    std::string name;
    int32_t flags;
};
struct EventRecord {
    SceUID uid;
    uint32_t attr;
    std::string name;
    uint32_t pattern;
    uint64_t last_user_data;
    bool auto_reset, cb_wakeup_only;
};
struct RwRecord {
    SceUID uid;
    uint32_t attr;
    std::string name;
    SceUID writer;
    int32_t lock_count;
    std::vector<std::pair<SceUID, int32_t>> read_holds;
};
struct CondRecord {
    SceUID uid;
    uint32_t attr;
    std::string name;
    SceUID mutex_uid;
};
struct PipeRecord {
    SceUID uid;
    uint32_t attr;
    std::string name;
    uint32_t capacity;
    std::vector<char> data;
};

std::vector<MutexRecord> read_mutexes(Reader &in) {
    std::vector<MutexRecord> result;
    const uint32_t count = in.pod<uint32_t>();
    for (uint32_t i = 0; i < count && in.ok; ++i) {
        MutexRecord r;
        r.uid = in.pod<SceUID>();
        r.attr = in.pod<uint32_t>();
        r.name = in.str();
        r.init_count = in.pod<int32_t>();
        r.lock_count = in.pod<int32_t>();
        r.owner_id = in.pod<SceUID>();
        r.workarea = in.pod<Address>();
        result.push_back(std::move(r));
    }
    return result;
}

std::vector<CondRecord> read_condvars(Reader &in) {
    std::vector<CondRecord> result;
    const uint32_t count = in.pod<uint32_t>();
    for (uint32_t i = 0; i < count && in.ok; ++i) {
        CondRecord r;
        r.uid = in.pod<SceUID>();
        r.attr = in.pod<uint32_t>();
        r.name = in.str();
        r.mutex_uid = in.pod<SceUID>();
        result.push_back(std::move(r));
    }
    return result;
}

// Brings `objects` to exactly the saved set: objects that were created later are dropped, objects that were deleted since
// are recreated, the others are patched in place (other host structures may hold a pointer to them)
template <typename Map, typename Record, typename Make, typename Apply, typename Clear>
void reconcile(Map &objects, const std::vector<Record> &records, Make make, Apply apply, Clear clear) {
    std::set<SceUID> wanted;
    for (const Record &r : records)
        wanted.insert(r.uid);
    for (auto it = objects.begin(); it != objects.end();) {
        if (wanted.count(it->first)) {
            ++it;
        } else {
            clear(it->second);
            it = objects.erase(it);
        }
    }
    for (const Record &r : records) {
        auto it = objects.find(r.uid);
        if (it == objects.end())
            it = objects.emplace(r.uid, make(r)).first;
        apply(it->second, r);
    }
}

} // namespace

bool restore_objects(KernelState &kernel, MemState &mem, Reader &in, std::string &error) {
    (void)mem;

    // modules cannot be loaded or unloaded by a save state, so they must still be the same ones
    {
        const uint32_t count = in.pod<uint32_t>();
        std::set<SceUID> saved;
        for (uint32_t i = 0; i < count && in.ok; ++i)
            saved.insert(in.pod<SceUID>());
        if (!in.ok) {
            error = "The kernel data of the save state is damaged.";
            return false;
        }
        std::set<SceUID> now;
        {
            const std::lock_guard<std::mutex> lock(kernel.mutex);
            for (const auto &[uid, module] : kernel.loaded_modules)
                now.insert(uid);
        }
        if (saved != now) {
            error = "A game module was loaded or unloaded since the save, so this state cannot be loaded.";
            return false;
        }
    }

    std::vector<SemaRecord> semas;
    {
        const uint32_t count = in.pod<uint32_t>();
        for (uint32_t i = 0; i < count && in.ok; ++i) {
            SemaRecord r;
            r.uid = in.pod<SceUID>();
            r.attr = in.pod<uint32_t>();
            r.name = in.str();
            r.max = in.pod<int32_t>();
            r.val = in.pod<int32_t>();
            r.init_val = in.pod<int32_t>();
            semas.push_back(std::move(r));
        }
    }
    const std::vector<MutexRecord> mutexes = read_mutexes(in);
    const std::vector<MutexRecord> lwmutexes = read_mutexes(in);
    std::vector<EvfRecord> evfs;
    {
        const uint32_t count = in.pod<uint32_t>();
        for (uint32_t i = 0; i < count && in.ok; ++i) {
            EvfRecord r;
            r.uid = in.pod<SceUID>();
            r.attr = in.pod<uint32_t>();
            r.name = in.str();
            r.flags = in.pod<int32_t>();
            evfs.push_back(std::move(r));
        }
    }
    std::vector<EventRecord> events;
    {
        const uint32_t count = in.pod<uint32_t>();
        for (uint32_t i = 0; i < count && in.ok; ++i) {
            EventRecord r;
            r.uid = in.pod<SceUID>();
            r.attr = in.pod<uint32_t>();
            r.name = in.str();
            r.pattern = in.pod<uint32_t>();
            r.last_user_data = in.pod<uint64_t>();
            r.auto_reset = in.pod<uint8_t>() != 0;
            r.cb_wakeup_only = in.pod<uint8_t>() != 0;
            events.push_back(std::move(r));
        }
    }
    std::vector<RwRecord> rwlocks;
    {
        const uint32_t count = in.pod<uint32_t>();
        for (uint32_t i = 0; i < count && in.ok; ++i) {
            RwRecord r;
            r.uid = in.pod<SceUID>();
            r.attr = in.pod<uint32_t>();
            r.name = in.str();
            r.writer = in.pod<SceUID>();
            r.lock_count = in.pod<int32_t>();
            const uint32_t holds = in.pod<uint32_t>();
            for (uint32_t h = 0; h < holds && in.ok; ++h) {
                const SceUID thread_id = in.pod<SceUID>();
                const int32_t n = in.pod<int32_t>();
                r.read_holds.emplace_back(thread_id, n);
            }
            rwlocks.push_back(std::move(r));
        }
    }
    const std::vector<CondRecord> condvars = read_condvars(in);
    const std::vector<CondRecord> lwcondvars = read_condvars(in);
    std::vector<PipeRecord> pipes;
    {
        const uint32_t count = in.pod<uint32_t>();
        for (uint32_t i = 0; i < count && in.ok; ++i) {
            PipeRecord r;
            r.uid = in.pod<SceUID>();
            r.attr = in.pod<uint32_t>();
            r.name = in.str();
            r.capacity = in.pod<uint32_t>();
            const uint32_t used = in.pod<uint32_t>();
            if (!in.ok || r.capacity == 0 || used > r.capacity) {
                in.ok = false;
                break;
            }
            r.data.resize(used);
            if (used != 0)
                in.bytes(r.data.data(), used);
            pipes.push_back(std::move(r));
        }
    }
    if (!in.ok) {
        error = "The kernel data of the save state is damaged.";
        return false;
    }

    const std::lock_guard<std::mutex> lock(kernel.mutex);

    const auto find_thread = [&kernel](SceUID id) -> ThreadStatePtr {
        if (id == 0)
            return nullptr;
        const auto it = kernel.threads.find(id);
        return it == kernel.threads.end() ? nullptr : it->second;
    };

    reconcile(
        kernel.semaphores, semas,
        [](const SemaRecord &r) {
            const SemaphorePtr sema = std::make_shared<Semaphore>();
            sema->uid = r.uid;
            sema->attr = r.attr;
            sema->waiting_threads = make_queue(r.attr);
            return sema;
        },
        [](const SemaphorePtr &sema, const SemaRecord &r) {
            clear_queue(sema->waiting_threads);
            copy_name(sema->name, r.name);
            sema->attr = r.attr;
            sema->max = r.max;
            sema->val = r.val;
            sema->init_val = r.init_val;
            sema->deleted = false;
        },
        [](const SemaphorePtr &sema) { clear_queue(sema->waiting_threads); });

    const auto make_mutex = [](const MutexRecord &r) {
        const MutexPtr mutex = std::make_shared<Mutex>();
        mutex->uid = r.uid;
        mutex->attr = r.attr;
        mutex->waiting_threads = make_queue(r.attr);
        return mutex;
    };
    const auto apply_mutex = [&find_thread](const MutexPtr &mutex, const MutexRecord &r) {
        clear_queue(mutex->waiting_threads);
        copy_name(mutex->name, r.name);
        mutex->attr = r.attr;
        mutex->init_count = r.init_count;
        mutex->lock_count = r.lock_count;
        mutex->owner_id = r.owner_id;
        mutex->owner = find_thread(r.owner_id);
        mutex->workarea = Ptr<SceKernelLwMutexWork>(r.workarea);
        mutex->deleted = false;
    };
    const auto clear_mutex = [](const MutexPtr &mutex) { clear_queue(mutex->waiting_threads); };
    reconcile(kernel.mutexes, mutexes, make_mutex, apply_mutex, clear_mutex);
    reconcile(kernel.lwmutexes, lwmutexes, make_mutex, apply_mutex, clear_mutex);

    reconcile(
        kernel.eventflags, evfs,
        [](const EvfRecord &r) {
            const EventFlagPtr evf = std::make_shared<EventFlag>();
            evf->uid = r.uid;
            evf->attr = r.attr;
            evf->waiting_threads = make_queue(r.attr);
            return evf;
        },
        [](const EventFlagPtr &evf, const EvfRecord &r) {
            clear_queue(evf->waiting_threads);
            copy_name(evf->name, r.name);
            evf->attr = r.attr;
            evf->flags = r.flags;
            evf->deleted = false;
        },
        [](const EventFlagPtr &evf) { clear_queue(evf->waiting_threads); });

    reconcile(
        kernel.simple_events, events,
        [](const EventRecord &r) {
            const SimpleEventPtr event = std::make_shared<SimpleEvent>();
            event->uid = r.uid;
            event->attr = r.attr;
            event->waiting_threads = make_queue(r.attr);
            return event;
        },
        [](const SimpleEventPtr &event, const EventRecord &r) {
            clear_queue(event->waiting_threads);
            copy_name(event->name, r.name);
            event->attr = r.attr;
            event->pattern = r.pattern;
            event->last_user_data = r.last_user_data;
            event->auto_reset = r.auto_reset;
            event->cb_wakeup_only = r.cb_wakeup_only;
            event->deleted = false;
        },
        [](const SimpleEventPtr &event) { clear_queue(event->waiting_threads); });

    reconcile(
        kernel.rwlocks, rwlocks,
        [](const RwRecord &r) {
            const RWLockPtr rwlock = std::make_shared<RWLock>();
            rwlock->uid = r.uid;
            rwlock->attr = r.attr;
            rwlock->waiting_threads = make_queue(r.attr);
            return rwlock;
        },
        [&find_thread](const RWLockPtr &rwlock, const RwRecord &r) {
            clear_queue(rwlock->waiting_threads);
            copy_name(rwlock->name, r.name);
            rwlock->attr = r.attr;
            rwlock->writer = find_thread(r.writer);
            rwlock->lock_count = r.lock_count;
            rwlock->read_holds.clear();
            for (const auto &[thread_id, holds] : r.read_holds)
                rwlock->read_holds[thread_id] = holds;
            rwlock->deleted = false;
        },
        [](const RWLockPtr &rwlock) { clear_queue(rwlock->waiting_threads); });

    const auto find_mutex = [&kernel](SceUID uid) -> MutexPtr {
        if (uid == 0)
            return nullptr;
        if (const auto it = kernel.mutexes.find(uid); it != kernel.mutexes.end())
            return it->second;
        if (const auto it = kernel.lwmutexes.find(uid); it != kernel.lwmutexes.end())
            return it->second;
        return nullptr;
    };
    const auto make_cond = [](const CondRecord &r) {
        const CondvarPtr cond = std::make_shared<Condvar>();
        cond->uid = r.uid;
        cond->attr = r.attr;
        cond->waiting_threads = make_queue(r.attr);
        return cond;
    };
    const auto apply_cond = [&find_mutex](const CondvarPtr &cond, const CondRecord &r) {
        clear_queue(cond->waiting_threads);
        copy_name(cond->name, r.name);
        cond->attr = r.attr;
        cond->associated_mutex = find_mutex(r.mutex_uid);
        cond->deleted = false;
    };
    const auto clear_cond = [](const CondvarPtr &cond) { clear_queue(cond->waiting_threads); };
    reconcile(kernel.condvars, condvars, make_cond, apply_cond, clear_cond);
    reconcile(kernel.lwcondvars, lwcondvars, make_cond, apply_cond, clear_cond);

    reconcile(
        kernel.msgpipes, pipes,
        [](const PipeRecord &r) {
            const MsgPipePtr pipe = std::make_shared<MsgPipe>(r.capacity);
            pipe->uid = r.uid;
            pipe->attr = r.attr;
            pipe->receivers = make_queue(r.attr);
            pipe->senders = std::make_unique<FIFOThreadDataQueue<WaitingThreadData>>();
            return pipe;
        },
        [](const MsgPipePtr &pipe, const PipeRecord &r) {
            clear_queue(pipe->receivers);
            clear_queue(pipe->senders);
            copy_name(pipe->name, r.name);
            pipe->attr = r.attr;
            // empty the pipe, then put the saved bytes back
            const size_t used = pipe->data_buffer.Used();
            if (used != 0) {
                std::vector<char> discard(used);
                pipe->data_buffer.Remove(discard.data(), used);
            }
            if (!r.data.empty())
                pipe->data_buffer.Insert(r.data.data(), r.data.size());
            pipe->beingDeleted = false;
            pipe->remainingThreads = 0;
        },
        [](const MsgPipePtr &pipe) {
            clear_queue(pipe->receivers);
            clear_queue(pipe->senders);
        });
    return true;
}

bool reattach_cond_waiters(KernelState &kernel, MemState &mem, const std::vector<CondWaiter> &waiters, std::string &error) {
    for (const CondWaiter &waiter : waiters) {
        ThreadStatePtr thread;
        MutexPtr mutex;
        {
            const std::lock_guard<std::mutex> lock(kernel.mutex);
            if (const auto it = kernel.threads.find(waiter.thread_id); it != kernel.threads.end())
                thread = it->second;
            if (const auto it = kernel.mutexes.find(waiter.mutex_uid); it != kernel.mutexes.end())
                mutex = it->second;
            else if (const auto lw = kernel.lwmutexes.find(waiter.mutex_uid); lw != kernel.lwmutexes.end())
                mutex = lw->second;
        }
        if (!thread || !mutex) {
            error = "A thread waiting on a condition variable could not be restored.";
            return false;
        }

        SaveStateThreadView before;
        thread->savestate_view(before);

        {
            // the thread owned this mutex when it started waiting, the repeated call releases it again
            const std::lock_guard<std::mutex> lock(mutex->mutex);
            mutex->owner = thread;
            mutex->owner_id = thread->id;
            mutex->lock_count = 1;
            if (mutex->workarea) {
                if (SceKernelLwMutexWork *work = mutex->workarea.get(mem)) {
                    work->lockCount = 1;
                    work->owner = thread->id;
                }
            }
        }

        thread->release_pause();

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        bool parked = false;
        while (std::chrono::steady_clock::now() < deadline) {
            SaveStateThreadView now;
            thread->savestate_view(now);
            if (now.status == ThreadStatus::wait && now.wait_seq != before.wait_seq) {
                parked = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (!parked) {
            error = fmt::format("Thread \"{}\" did not go back to waiting on its condition variable.", thread->name);
            return false;
        }
    }
    return true;
}

} // namespace kernel_savestate
