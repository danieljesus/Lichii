// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <csignal>
#include <fcntl.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sys/mman.h>
#include <sys/prctl.h>
#include <ucontext.h>
#endif
#if defined(__GLIBC__) || defined(__APPLE__)
#include <dlfcn.h>
#include <execinfo.h>
#define HAS_BACKTRACE
#endif

#if defined(_WIN32) && defined(_MSC_VER)
extern "C" void** __cdecl __current_exception();
#endif

#include "common/common_types.h"
#include "common/crash_record.h"
#include "common/fs/host_path.h"
#include "common/nx2_activity.h"

namespace Common::CrashRecord {
namespace {

constexpr size_t MaxFrames = 64;

#ifdef _WIN32
using PathChar = wchar_t;
constexpr std::string_view MainModule = "lichii.exe";
#else
using PathChar = char;
constexpr std::string_view MainModule = "lichii";
#endif

std::array<PathChar, 32768> record_path{};
std::atomic<bool> enabled{};
std::atomic<const std::string*> context{};

std::atomic_flag written;
thread_local std::optional<MemoryNumbers::Refused> memory_error;

/// The record while it is written. Its text is collected first, so that most of a record is there
/// even when looking up a module blocks.
class File {
public:
    File() {
#ifdef _WIN32
        file = CreateFileW(record_path.data(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
#else
        file = open(record_path.data(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
#endif
    }

    ~File() {
        Flush();
#ifdef _WIN32
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
        }
#else
        if (file >= 0) {
            close(file);
        }
#endif
    }

    File& operator<<(std::string_view text) {
        while (!text.empty()) {
            if (used == buffer.size()) {
                Flush();
            }
            const size_t count = std::min(text.size(), buffer.size() - used);
            std::memcpy(buffer.data() + used, text.data(), count);
            used += count;
            text.remove_prefix(count);
        }
        return *this;
    }

    File& Hex(u64 value) {
        std::array<char, 18> text;
        size_t at = text.size();
        do {
            text[--at] = "0123456789abcdef"[value & 15];
            value >>= 4;
        } while (value != 0);
        text[--at] = 'x';
        text[--at] = '0';
        return *this << std::string_view{text.data() + at, text.size() - at};
    }

    void Flush() {
#ifdef _WIN32
        DWORD done = 0;
        if (file != INVALID_HANDLE_VALUE) {
            WriteFile(file, buffer.data(), static_cast<DWORD>(used), &done, nullptr);
        }
#else
        size_t done = 0;
        while (file >= 0 && done < used) {
            const ssize_t count = write(file, buffer.data() + done, used - done);
            if (count <= 0) {
                break;
            }
            done += static_cast<size_t>(count);
        }
#endif
        used = 0;
    }

private:
#ifdef _WIN32
    HANDLE file;
#else
    int file;
#endif
    std::array<char, 1024> buffer;
    size_t used{};
};

std::string_view FileName(std::string_view path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

struct Module {
    std::uintptr_t base{};
    std::array<char, 260> path{};
};

/// The module that holds an address, with a base of 0 when none does, as for JIT code.
Module ModuleAt(const void* address) {
    Module module;
#ifdef _WIN32
    HMODULE handle{};
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(address), &handle)) {
        module.base = reinterpret_cast<std::uintptr_t>(handle);
        GetModuleBaseNameA(GetCurrentProcess(), handle, module.path.data(),
                           static_cast<DWORD>(module.path.size() - 1));
    }
#elif defined(HAS_BACKTRACE)
    Dl_info info{};
    if (dladdr(address, &info) != 0 && info.dli_fname != nullptr) {
        module.base = reinterpret_cast<std::uintptr_t>(info.dli_fbase);
        const std::string_view name = FileName(info.dli_fname);
        std::memcpy(module.path.data(), name.data(),
                    std::min(name.size(), module.path.size() - 1));
    }
#endif
    return module;
}

#if defined(_WIN32) && defined(_MSC_VER)

constexpr DWORD CppExceptionCode = 0xE06D7363;
constexpr ULONG_PTR CppExceptionMagic = 0x19930520;
constexpr u32 CatchableTypeStdBadAlloc = 0x10;

struct WinThrowInfo {
    u32 attributes;
    u32 unwind;
    u32 forward_compat;
    u32 catchable_types;
};
static_assert(sizeof(WinThrowInfo) == 16);

thread_local bool last_throw_bad_alloc{};
thread_local void* last_throw_frame{};

bool Readable(const void* address, size_t size) {
    if (address == nullptr || size == 0) {
        return false;
    }
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(address, &info, sizeof(info)) != sizeof(info) ||
        info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
        return false;
    }
    const uintptr_t start = reinterpret_cast<uintptr_t>(address);
    const uintptr_t region = reinterpret_cast<uintptr_t>(info.BaseAddress);
    return start >= region && size <= region + info.RegionSize - start;
}

bool ThrownTypeIsBadAlloc(const EXCEPTION_RECORD& record) {
    if (record.NumberParameters < 3) {
        return false;
    }
#if defined(_WIN64)
    const uintptr_t image_base =
        record.NumberParameters >= 4 ? static_cast<uintptr_t>(record.ExceptionInformation[3]) : 0;
#else
    const uintptr_t image_base = 0;
#endif
    const uintptr_t throw_info_address =
        static_cast<uintptr_t>(record.ExceptionInformation[2]);
    WinThrowInfo info{};
    if (!Readable(reinterpret_cast<const void*>(throw_info_address), sizeof(info))) {
        return false;
    }
    std::memcpy(&info, reinterpret_cast<const void*>(throw_info_address), sizeof(info));
    if (info.catchable_types == 0) {
        return false;
    }
    const uintptr_t array_address = image_base + static_cast<uintptr_t>(info.catchable_types);
    s32 count{};
    if (!Readable(reinterpret_cast<const void*>(array_address), sizeof(count))) {
        return false;
    }
    std::memcpy(&count, reinterpret_cast<const void*>(array_address), sizeof(count));
    if (count <= 0 || count > 64) {
        return false;
    }
    for (s32 i = 0; i < count; ++i) {
        const uintptr_t slot =
            array_address + sizeof(s32) + static_cast<size_t>(i) * sizeof(u32);
        u32 type_ref{};
        if (!Readable(reinterpret_cast<const void*>(slot), sizeof(type_ref))) {
            return false;
        }
        std::memcpy(&type_ref, reinterpret_cast<const void*>(slot), sizeof(type_ref));
        if (type_ref == 0) {
            continue;
        }
        const uintptr_t type_address = image_base + static_cast<uintptr_t>(type_ref);
        u32 properties{};
        if (Readable(reinterpret_cast<const void*>(type_address), sizeof(properties))) {
            std::memcpy(&properties, reinterpret_cast<const void*>(type_address),
                        sizeof(properties));
            if ((properties & CatchableTypeStdBadAlloc) != 0) {
                return true;
            }
        }
    }
    return false;
}

bool EqualsIgnoreCase(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (size_t i = 0; i < left.size(); ++i) {
        const auto lower = [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        };
        if (lower(left[i]) != lower(right[i])) {
            return false;
        }
    }
    return true;
}

bool IsSystemModule(std::string_view name) {
    return EqualsIgnoreCase(name, "ntdll.dll") || EqualsIgnoreCase(name, "kernelbase.dll") ||
           EqualsIgnoreCase(name, "kernel32.dll");
}

const EXCEPTION_RECORD* CurrentExceptionRecord() {
    void** const slot = __current_exception();
    if (!Readable(slot, sizeof(void*))) {
        return nullptr;
    }
    const void* record{};
    std::memcpy(&record, slot, sizeof(record));
    if (!Readable(record, sizeof(EXCEPTION_RECORD))) {
        return nullptr;
    }
    const auto* exception = static_cast<const EXCEPTION_RECORD*>(record);
    if (exception->ExceptionCode != CppExceptionCode || exception->NumberParameters < 3) {
        return nullptr;
    }
    return exception;
}

/// The first return address above RaiseException, whichever module it is in: the call to
/// RaiseException in _CxxThrowException or __ExceptionPtrRethrow. It stays on the stack only
/// while that throw is being dispatched, not in an enclosing catch block.
void CaptureThrowFrame() {
    last_throw_frame = nullptr;
    std::array<void*, MaxFrames> frames{};
    const USHORT count = RtlCaptureStackBackTrace(0, static_cast<DWORD>(frames.size()),
                                                  frames.data(), nullptr);
    bool in_system = false;
    for (USHORT i = 0; i < count; ++i) {
        if (frames[i] == nullptr) {
            continue;
        }
        const Module module = ModuleAt(frames[i]);
        const bool system = IsSystemModule(FileName(module.path.data()));
        if (!in_system) {
            if (system) {
                in_system = true;
            }
            continue;
        }
        if (!system) {
            last_throw_frame = frames[i];
            return;
        }
    }
}

LONG CALLBACK OnCppException(EXCEPTION_POINTERS* pointers) {
    if (pointers == nullptr || pointers->ExceptionRecord == nullptr) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const EXCEPTION_RECORD& record = *pointers->ExceptionRecord;
    if (record.ExceptionCode != CppExceptionCode || record.NumberParameters < 3 ||
        record.ExceptionInformation[0] != CppExceptionMagic) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const EXCEPTION_RECORD* thrown = &record;
    if (record.ExceptionInformation[2] == 0) {
        // A bare throw; rethrows the exception currently being handled, which is not always the
        // last throw this thread saw.
        thrown = CurrentExceptionRecord();
    }
    last_throw_bad_alloc = thrown != nullptr && ThrownTypeIsBadAlloc(*thrown);
    last_throw_frame = nullptr;
    if (last_throw_bad_alloc) {
        CaptureThrowFrame();
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/// Whether a C++ throw is still being dispatched on this thread. Its raising frame stays on the
/// stack until the exception is caught or ends the thread; a later terminate has a different one.
bool ThrowOnStack() {
    if (last_throw_frame == nullptr) {
        return false;
    }
    std::array<void*, MaxFrames> frames{};
    const USHORT count = RtlCaptureStackBackTrace(0, static_cast<DWORD>(frames.size()),
                                                  frames.data(), nullptr);
    for (USHORT i = 0; i < count; ++i) {
        if (frames[i] == last_throw_frame) {
            return true;
        }
    }
    return false;
}

#endif

#if defined(__linux__) && defined(__GLIBC__)

constexpr std::array<std::pair<int, const char*>, 6> Signals{{{SIGSEGV, "SIGSEGV"},
                                                              {SIGBUS, "SIGBUS"},
                                                              {SIGILL, "SIGILL"},
                                                              {SIGFPE, "SIGFPE"},
                                                              {SIGTRAP, "SIGTRAP"},
                                                              {SIGABRT, "SIGABRT"}}};

void* ProgramCounter(const void* raw_context) {
    const auto& machine = static_cast<const ucontext_t*>(raw_context)->uc_mcontext;
#if defined(__x86_64__)
    return reinterpret_cast<void*>(machine.gregs[REG_RIP]);
#elif defined(__aarch64__)
    return reinterpret_cast<void*>(machine.pc);
#elif defined(__riscv)
    return reinterpret_cast<void*>(machine.__gregs[REG_PC]);
#elif defined(__loongarch__)
    return reinterpret_cast<void*>(machine.__pc);
#else
    static_cast<void>(machine);
    return nullptr;
#endif
}

bool IsMapped(const void* address) {
    const auto page = static_cast<std::uintptr_t>(getpagesize());
    unsigned char resident;
    return mincore(reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(address) & ~(page - 1)),
                   1, &resident) == 0;
}

/// Where a function returns to that failed at its first instruction.
void* ReturnAddress(const void* raw_context) {
    const auto& machine = static_cast<const ucontext_t*>(raw_context)->uc_mcontext;
#if defined(__x86_64__)
    void* const* const stack = reinterpret_cast<void**>(machine.gregs[REG_RSP]);
    return IsMapped(stack) ? *stack : nullptr;
#elif defined(__aarch64__)
    return reinterpret_cast<void*>(machine.regs[30]);
#else
    static_cast<void>(machine);
    return nullptr;
#endif
}

/// The crashed thread's stack from the instruction that failed on. Returns the number of frames.
size_t CrashedStack(const void* raw_context, std::span<void*, MaxFrames> frames) {
    void* const pc = ProgramCounter(raw_context);
    if (!IsMapped(pc)) {
        // A call to a bad address. The unwinder would read the code there and crash too.
        void* const caller = ReturnAddress(raw_context);
        frames[0] = caller != nullptr ? caller : pc;
        return 1;
    }
    const auto end = frames.begin() + backtrace(frames.data(), static_cast<int>(frames.size()));
    const auto first = std::find(frames.begin(), end, pc);
    if (first == end) {
        frames[0] = pc;
        return 1;
    }
    return static_cast<size_t>(std::copy(first, end, frames.begin()) - frames.begin());
}

std::atomic<pid_t> crashed_thread{};

void OnSignal(int number, siginfo_t* info, void* raw_context) {
    pid_t none = 0;
    const pid_t self = gettid();
    if (!crashed_thread.compare_exchange_strong(none, self) && none != self) {
        // Another thread is writing the record, and ends the process when it is done.
        for (;;) {
            pause();
        }
    }
    // The signal does what it did without this handler: returning runs the instruction that
    // failed again. That also ends a crash in here.
    std::signal(number, SIG_DFL);
    if (none == 0) {
        // Looking up a module waits for the dynamic linker, which this thread may have locked.
        std::signal(SIGALRM, SIG_DFL);
        sigset_t alarms;
        sigemptyset(&alarms);
        sigaddset(&alarms, SIGALRM);
        pthread_sigmask(SIG_UNBLOCK, &alarms, nullptr);
        alarm(10);

        std::array<void*, MaxFrames> frames;
        const size_t count = CrashedStack(raw_context, frames);
        std::array<char, 17> thread{};
        if (self == getpid()) {
            // Its name is the program's, which the player can change.
            std::strcpy(thread.data(), "main");
        } else {
            prctl(PR_GET_NAME, thread.data());
        }
        const auto name = std::ranges::find(Signals, number, &std::pair<int, const char*>::first);
        Write({.kind = Kind::Crash,
               .code = name->second,
               .thread = thread.data(),
               .frames = std::span<void* const>{frames.data(), count}});
        alarm(0);
    }
    if (info->si_code <= 0 || number == SIGTRAP) {
        // Sent by abort() or another process, or a breakpoint, which the program would go on
        // after: no instruction would raise it again.
        raise(number);
    }
}

#endif

/// Runs when an exception leaves a thread uncaught. std::bad_alloc is a failed request for host
/// memory, so the record and the next start's report say so. Rethrowing the exception_ptr allocates
/// nothing.
void OnTerminate() {
    NoteTerminatingException();
    std::abort();
}

} // Anonymous namespace

void NoteTerminatingException() noexcept {
    // A known refusal is already recorded. Do not rethrow its exception: the MSVC runtime may copy
    // it, and a destructor that clears the flag would lose the refusal.
    if (memory_error) {
        return;
    }
#if defined(_WIN32) && defined(_MSC_VER)
    if (last_throw_bad_alloc && ThrowOnStack()) {
        memory_error = MemoryNumbers::Refused{};
    }
#else
    bool bad_alloc = false;
    try {
        if (const std::exception_ptr error = std::current_exception()) {
            try {
                std::rethrow_exception(error);
            } catch (const std::bad_alloc&) {
                bad_alloc = true;
            } catch (...) {
            }
        }
    } catch (...) {
    }
    if (bad_alloc) {
        memory_error = MemoryNumbers::Refused{};
    }
#endif
}

void InstallThreadHandler() {
#ifdef _WIN32
    std::set_terminate(OnTerminate);
#endif
}

void InstallHandlers() {
    std::set_terminate(OnTerminate);
#if defined(_WIN32) && defined(_MSC_VER)
    static std::once_flag once;
    std::call_once(once, [] { AddVectoredExceptionHandler(1, OnCppException); });
#endif
#if defined(__linux__) && defined(__GLIBC__)
    static std::once_flag once;
    std::call_once(once, [] {
        // The first call loads the unwinder, which must not happen in a crashed process.
        void* frame;
        backtrace(&frame, 1);
        for (const auto& [number, name] : Signals) {
            struct sigaction action {};
            action.sa_sigaction = OnSignal;
            action.sa_flags = SA_SIGINFO | SA_ONSTACK;
            sigemptyset(&action.sa_mask);
            sigaction(number, &action, nullptr);
        }
    });
#endif
}

void Enable(const std::filesystem::path& directory) {
    std::error_code error;
    std::filesystem::create_directories(FS::NativePath(directory), error);
#ifdef _WIN32
    const auto process = GetCurrentProcessId();
#else
    const auto process = getpid();
#endif
    const auto path = FS::NativePath(directory / ("crash-" + std::to_string(process) + ".txt")).native();
    if (enabled || path.size() >= record_path.size()) {
        return;
    }
    std::ranges::copy(path, record_path.begin());
    record_path[path.size()] = 0;
    enabled = true;
}

void Disable() {
    enabled = false;
}

void SetContext(std::string text) {
    static std::mutex mutex;
    // A crash can read the old one at any time, so they are kept. There are a few per game.
    static std::vector<std::unique_ptr<const std::string>> kept;
    std::ranges::replace(text, '\n', ' ');
    std::scoped_lock lock{mutex};
    kept.push_back(std::make_unique<const std::string>(std::move(text)));
    context = kept.back().get();
}

void Write(const Failure& failure) {
    if (!enabled || written.test_and_set()) {
        return;
    }
    File file;
    file << "lichii-crash-record 1\n";
    if (const std::string* const line = context) {
        file << "context " << *line << "\n";
    }
    file << "kind "
         << (failure.kind == Kind::DeviceLost ? "device_lost"
             : memory_error                   ? "out_of_memory"
                                              : "crash")
         << "\ncode " << failure.code
         << "\nwhere " << failure.where << "\nthread " << failure.thread << "\n";
    if (Nx2Activity::LastGuestPresentNs() != 0) {
        file << "presented\n";
    }
    file.Flush();
    const MemoryNumbers::Numbers memory =
        MemoryNumbers::Now(memory_error.value_or(MemoryNumbers::Refused{}));
    for (const auto& [name, number] : MemoryNumbers::Names) {
        if (memory.*number) {
            file << "memory " << name << " ";
            file.Hex(*(memory.*number)) << "\n";
        }
    }
    file.Flush();
    // The program can have any name on the player's PC, so it is told apart by its address.
    const std::uintptr_t main = ModuleAt(reinterpret_cast<const void*>(&Enable)).base;
    for (void* const frame : failure.frames.first(std::min(failure.frames.size(), MaxFrames))) {
        const Module module = ModuleAt(frame);
        if (module.base == 0) {
            // Code in no module is the game's, but a bad address is nobody's.
            file << (reinterpret_cast<std::uintptr_t>(frame) < 0x10000 ? "frame other 0x0\n"
                                                                       : "frame guest 0x0\n");
            continue;
        }
        file << "frame " << (module.base == main ? MainModule : FileName(module.path.data()))
             << " ";
        file.Hex(reinterpret_cast<std::uintptr_t>(frame) - module.base) << "\n";
    }
    file << "end\n";
}

std::optional<MemoryNumbers::Refused> SetOutOfMemory(
    std::optional<MemoryNumbers::Refused> refused) {
    return std::exchange(memory_error, refused);
}

void WriteHere(Kind kind, std::source_location where, const char* code) {
    std::array<void*, MaxFrames> frames;
#ifdef _WIN32
    const size_t count = RtlCaptureStackBackTrace(0, static_cast<DWORD>(MaxFrames), frames.data(),
                                                  nullptr);
#elif defined(HAS_BACKTRACE)
    const auto count = static_cast<size_t>(backtrace(frames.data(), static_cast<int>(MaxFrames)));
#else
    const size_t count = 0;
#endif
    Write({.kind = kind,
           .code = code,
           .where = FileName(where.file_name()).data(),
           // Without this function
           .frames = std::span<void* const>{frames.data(), count}.subspan(count != 0 ? 1 : 0)});
}

} // namespace Common::CrashRecord
