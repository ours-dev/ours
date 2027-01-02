/// SPDX-License-Identifier: MIT
/// Copyright (c) 2026 ours Developers
#ifndef OURS_PROCESS_ARGS_HPP
#define OURS_PROCESS_ARGS_HPP 1

// processargs: the one message a new process is started with.
//
// A process begins with a single handle in %rdi, its bootstrap channel, and
// the first message on that channel carries everything else it is given --
// the handles, each tagged with what it is for, and its arguments,
// environment and namespace names. One register can say only one thing;
// this message can say as much as a channel message holds.
//
// The layout, and the handle types' numbers, are ABI and never change:
//
//   [ProcArgs][u32 uandle_info x num_handles][args][environ][names]
//
// Every *_off counts bytes from the start of the message. Each string section
// is |*_num| NUL-terminated strings back to back, with no length prefix and
// no padding anywhere. The message's i-th handle is described by the i-th
// uandle_info. The protocol word (PROCARGS_PROTOCOL) comes first, and the
// decoder refuses a message that does not start with it, so that nothing
// else that arrives on the channel is read as processargs.
//
// There is one encoder, encode_process_args() below, and one decoder,
// ort::ProcessArgs (//system/lib/ort); everything that starts a
// process -- the kernel for the first one, the launcher for the rest --
// writes the message with the former (design 3.3).

#include <ours/channel.hpp>
#include <ours/status.hpp>
#include <ours/syscall.hpp>
#include <ours/types.hpp>

#include <span>
#include <string_view>

#include <cstddef>
#include <cstring>

namespace ours {
/// The fixed head of a processargs message.
struct ProcArgs {
    /// PROCARGS_PROTOCOL.
    u32 protocol;
    /// PROCARGS_VERSION.
    u32 version;

    /// Where the uandle_info array starts. Its length is the number of handles
    /// the message carries, which the message itself does not repeat.
    u32 uandle_info_off;

    /// The command line, argv[0] first.
    u32 args_off;
    u32 args_num;

    /// Conventionally NAME=VALUE, but nothing checks that.
    u32 environ_off;
    u32 environ_num;

    /// The paths the NsDir handles are mounted at: an NsDir handle's arg is an
    /// index into these.
    u32 names_off;
    u32 names_num;
};
static_assert(sizeof(ProcArgs) == 36);
static_assert(alignof(ProcArgs) == 4);
static_assert(offsetof(ProcArgs, uandle_info_off) == 8);
static_assert(offsetof(ProcArgs, args_off) == 12);
static_assert(offsetof(ProcArgs, environ_off) == 20);
static_assert(offsetof(ProcArgs, names_off) == 28);
static_assert(offsetof(ProcArgs, names_num) == 32);

/// "OPAR" in memory (Ours ProcARgs): the word that marks a message as this
/// format, checked before anything else in it is read.
inline constexpr auto PROCARGS_PROTOCOL = u32{0x5241'504f};

inline constexpr auto PROCARGS_VERSION = u32{1};

/// What a startup handle is for. The values are ABI and never change (design 3.3); new types go in
/// 0xe0-0xef, the range kept free for them. VmoVdso goes to the process that starts others: it maps
/// the vDSO's VMO into each, and the kernel registers the mapping as that process's vDSO.
enum class HandleType : u8 {
    ProcSelf = 0x01,
    ThreadSelf = 0x02,
    JobDefault = 0x03,
    VmaRoot = 0x04,
    VmaLoaded = 0x05,
    VmoVdso = 0x11,
    VmoStack = 0x13,
    VmoExecutable = 0x14,
    VmoBootdata = 0x1a,
    VmoBootfs = 0x1b,
    NsDir = 0x20,
    Fd = 0x30,
    DirectoryRequest = 0x3b,
    LogSink = 0x3d,
    Resource = 0x3f,
    MmioResource = 0x50,
    IrqResource = 0x51,
    IoportResource = 0x52,
    SystemResource = 0x54,

    /// The crash record the previous boot's panic left, as a read-only VMO
    /// holding its text, the panic's message first. Present only when there
    /// was one. It has a type of its own, in the 0xe0 range, rather than a
    /// generic file type told apart by the VMO's name: VMOs have no names
    /// here.
    VmoCrashlog = 0xe0,

    /// The machine's ACPI tables, as a read-only VMO in the layout of
    /// <ours/acpi_tables.hpp>: a directory, then the firmware's own bytes.
    /// Present only when the platform read ACPI tables. The root serves it on
    /// as the built-in ours.boot.Acpi.
    VmoAcpi = 0xe1,

    /// The optional companion MMIO counter page: a read-only physical VMO mapped at
    /// `VDSO_MMIO_COUNTER_BASE` when `VdsoTimePage::mode` uses `ClockReadMode::Mmio64`.
    /// Absent when an instruction-based counter (such as TSC) or syscall fallback is used.
    VmoClockPage = 0xe2,

    /// The kernel's measurement counters, as a read-only VMO of the counts of every CPU, in the
    /// layout of <ours/counters.hpp>. A handle to it is the right to read them. The root serves it
    /// on once the manifests route it.
    VmoCounters = 0xe3,

    /// What names the counts of VmoCounters: a read-only VMO of a table of descriptors, in the
    /// layout of <ours/counters.hpp>. Always handed with VmoCounters.
    VmoCounterNames = 0xe4,

    /// The shared read-only `VdsoTimePage` RAM VMO (<ours/vdso_time_page.hpp>), mapped at
    /// `VDSO_TIME_PAGE_BASE` in every process so the vDSO can read the active time anchor and
    /// dispatch on `ClockReadMode` without trapping into the kernel.
    VmoTimePage = 0xe5,
    User0 = 0xf0,
    User1 = 0xf1,
    User2 = 0xf2,
};

/// A uandle_info: the type in bits 0-7, a type-specific argument in bits
/// 16-31 (an index into names for NsDir, a file descriptor number for Fd,
/// usually 0).
[[nodiscard]]
constexpr auto uandle_info(HandleType const type, u16 const arg) -> u32 {
    return u32(type) | u32(arg) << 16;
}

[[nodiscard]]
constexpr auto uandle_info_type(u32 const info) -> HandleType {
    return static_cast<HandleType>(info & 0xff);
}

[[nodiscard]]
constexpr auto uandle_info_arg(u32 const info) -> u16 {
    return static_cast<u16>(info >> 16);
}

/// Bits 8-15 of a uandle_info, which are unused and must be zero. The
/// encoder and the decoder both refuse a value that sets any, rather than
/// masking them off.
inline constexpr auto HANDLE_INFO_RESERVED = u32{0xff00};

/// How many of the image's command-line options the kernel relays to the
/// first process as environment strings, and how many bytes they may take
/// together, each with its NUL (collect_user_options() in
/// //kernel/lib/userabi/src/userboot.cpp).
///
/// Here, beside the format, because more than the kernel sizes buffers by
/// them. The options travel on -- userboot hands init the ones that are not
/// its own, and init builds a command's argv out of one -- and each hop
/// writes a new message into a fixed buffer. With the bound in one place
/// every buffer is sized from it and fits by construction; spelled out in
/// each program, a kernel that raised its bound would leave the others to
/// find out at run time, as a BufferTooSmall on the boot path.
///
/// Generous for what exists -- two option families -- without letting a
/// runaway command line decide the size of a kernel stack frame.
inline constexpr u32 MAX_USER_OPTIONS = 8;
inline constexpr usize USER_OPTIONS_BYTES = 384;

namespace process_args_detail {
    /// Adds the encoded size of |strings| -- each one's bytes and its NUL --
    /// to |size|.
    [[nodiscard]]
    inline auto add_strings(std::span<std::string_view const> const strings, usize &size)
        -> Status {
        for (auto const string: strings) {
            // A NUL inside a string would end it early, and the reader would
            // find one string more than the writer wrote.
            if (string.find('\0') != std::string_view::npos) {
                return Status::InvArgs;
            }
            size += string.size() + 1;
            if (size > CHANNEL_MAX_MSG_BYTES) {
                return Status::OutOfRange;
            }
        }
        return Status::Ok;
    }

    inline auto put_strings(u8 *const out, usize &at,
                            std::span<std::string_view const> const strings) -> void {
        for (auto const string: strings) {
            std::memcpy(out + at, string.data(), string.size());
            at += string.size();
            out[at++] = 0;
        }
    }
} // namespace process_args_detail

/// Writes a processargs message into |out| and its length into |length|.
///
/// |uandle_info| describes the handles the caller will send alongside, in the
/// same order; this writes only the bytes, and the caller passes the handles
/// to channel_write itself. Nothing is allocated, so the kernel can use this
/// on a buffer of its own as well as a program can.
///
///   InvArgs         a string contains a NUL, or a uandle_info sets reserved
///                   bits;
///   OutOfRange      more handles, or more bytes, than one channel message
///                   may carry -- a message that could never be sent;
///   BufferTooSmall  it would fit a message but not |out|.
///
/// Nothing is written unless the answer is Ok. The layout: the header, the
/// uandle_info array straight after it, then args, environ and names, with
/// no padding; an empty section's offset is where it would have started.
[[nodiscard]]
inline auto encode_process_args(std::span<u8> const out, std::span<u32 const> const uandle_info,
                                std::span<std::string_view const> const args,
                                std::span<std::string_view const> const environ,
                                std::span<std::string_view const> const names, u32 *const length)
    -> Status {
    if (uandle_info.size() > CHANNEL_MAX_MSG_HANDLES) {
        return Status::OutOfRange;
    }
    for (auto const info: uandle_info) {
        if ((info & HANDLE_INFO_RESERVED) != 0) {
            return Status::InvArgs;
        }
    }

    // Sizes first, so that a message that cannot be written leaves |out|
    // untouched. Every sum stays below CHANNEL_MAX_MSG_BYTES, which is what
    // makes the narrowing to u32 below exact.
    auto size = usize{sizeof(ProcArgs)};
    auto const uandle_info_off = size;
    size += uandle_info.size() * sizeof(u32);
    auto const args_off = size;
    if (auto const status = process_args_detail::add_strings(args, size); status != Status::Ok) {
        return status;
    }
    auto const environ_off = size;
    if (auto const status = process_args_detail::add_strings(environ, size); status != Status::Ok) {
        return status;
    }
    auto const names_off = size;
    if (auto const status = process_args_detail::add_strings(names, size); status != Status::Ok) {
        return status;
    }
    if (size > CHANNEL_MAX_MSG_BYTES) {
        return Status::OutOfRange;
    }
    if (size > out.size()) {
        return Status::BufferTooSmall;
    }

    auto const header = ProcArgs{
        .protocol = PROCARGS_PROTOCOL,
        .version = PROCARGS_VERSION,
        .uandle_info_off = static_cast<u32>(uandle_info_off),
        .args_off = static_cast<u32>(args_off),
        .args_num = static_cast<u32>(args.size()),
        .environ_off = static_cast<u32>(environ_off),
        .environ_num = static_cast<u32>(environ.size()),
        .names_off = static_cast<u32>(names_off),
        .names_num = static_cast<u32>(names.size()),
    };
    std::memcpy(out.data(), &header, sizeof(header));
    if (!uandle_info.empty()) {
        std::memcpy(out.data() + uandle_info_off, uandle_info.data(),
                    uandle_info.size() * sizeof(u32));
    }
    auto at = args_off;
    process_args_detail::put_strings(out.data(), at, args);
    process_args_detail::put_strings(out.data(), at, environ);
    process_args_detail::put_strings(out.data(), at, names);

    *length = static_cast<u32>(size);
    return Status::Ok;
}
} // namespace ours

#endif // #ifndef OURS_PROCESS_ARGS_HPP
