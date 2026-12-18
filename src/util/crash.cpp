// SPDX-License-Identifier: GPL-3.0-or-later
#include "util/crash.h"

#include <csignal>
#include <cstdint>
#include <cstring>
#include <execinfo.h>
#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

namespace urdp {

namespace {

// Only async-signal-safe calls below: write(), open()/read()/close(),
// prctl(), process_vm_readv(), backtrace() (its unwinder loaded
// beforehand), backtrace_symbols_fd(), sigaction(), raise(). No allocation.

void put(const char* s) { (void)!write(STDERR_FILENO, s, strlen(s)); }

void put_hex(uintptr_t v)
{
    char buf[2 + 16 + 1];
    char* p = buf + sizeof(buf) - 1;
    *p = 0;
    do {
        *--p = "0123456789abcdef"[v & 0xF];
        v >>= 4;
    } while (v);
    *--p = 'x';
    *--p = '0';
    put(p);
}

void put_dec(long v)
{
    char buf[24];
    char* p = buf + sizeof(buf) - 1;
    *p = 0;
    const bool neg = v < 0;
    unsigned long u = neg ? 0UL - static_cast<unsigned long>(v) : static_cast<unsigned long>(v);
    do {
        *--p = static_cast<char>('0' + u % 10);
        u /= 10;
    } while (u);
    if (neg)
        *--p = '-';
    put(p);
}

// Copies n bytes at addr; false where that memory cannot be read (instead
// of faulting).
bool read_memory(uintptr_t addr, void* out, size_t n)
{
    iovec local{out, n};
    iovec remote{reinterpret_cast<void*>(addr), n};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}

// The executable mappings, from /proc/self/maps.
struct Range
{
    uintptr_t lo, hi;
};
constexpr size_t kMaxRanges = 2048;
Range g_code[kMaxRanges];
size_t g_code_n = 0;

uintptr_t parse_hex(const char*& p, const char* end)
{
    uintptr_t v = 0;
    for (; p < end; p++) {
        const char c = *p;
        int d;
        if (c >= '0' && c <= '9')
            d = c - '0';
        else if (c >= 'a' && c <= 'f')
            d = c - 'a' + 10;
        else
            break;
        v = (v << 4) | static_cast<uintptr_t>(d);
    }
    return v;
}

void load_code_ranges()
{
    g_code_n = 0;
    const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    static char buf[4096];
    size_t have = 0;
    for (;;) {
        const ssize_t n = read(fd, buf + have, sizeof(buf) - have);
        if (n <= 0)
            break;
        have += static_cast<size_t>(n);
        size_t start = 0;
        for (size_t i = 0; i < have; i++) {
            if (buf[i] != '\n')
                continue;
            // "lo-hi perms ..."
            const char* p = buf + start;
            const char* end = buf + i;
            const uintptr_t lo = parse_hex(p, end);
            if (p < end && *p == '-') {
                p++;
                const uintptr_t hi = parse_hex(p, end);
                if (end - p >= 4 && p[3] == 'x' && g_code_n < kMaxRanges)
                    g_code[g_code_n++] = {lo, hi};
            }
            start = i + 1;
        }
        // keep the partial last line
        memmove(buf, buf + start, have - start);
        have -= start;
        if (have == sizeof(buf))
            have = 0;  // a line longer than the buffer: skip it
    }
    close(fd);
}

bool is_code(uintptr_t a)
{
    for (size_t i = 0; i < g_code_n; i++)
        if (a >= g_code[i].lo && a < g_code[i].hi)
            return true;
    return false;
}

void put_symbol(uintptr_t a)
{
    void* f = reinterpret_cast<void*>(a);
    backtrace_symbols_fd(&f, 1, STDERR_FILENO);
}

// Where the thread was. link: the return address where the CPU keeps it in a
// register, else 0 (it is at sp).
struct Registers
{
    uintptr_t pc = 0, sp = 0, frame = 0, link = 0;
};

// False on a CPU not known here: the report goes on with the backtrace only.
bool read_registers(const ucontext_t& uc, Registers* r)
{
#if defined(__x86_64__)
    r->pc = static_cast<uintptr_t>(uc.uc_mcontext.gregs[REG_RIP]);
    r->sp = static_cast<uintptr_t>(uc.uc_mcontext.gregs[REG_RSP]);
    r->frame = static_cast<uintptr_t>(uc.uc_mcontext.gregs[REG_RBP]);
    return true;
#elif defined(__aarch64__)
    r->pc = uc.uc_mcontext.pc;
    r->sp = uc.uc_mcontext.sp;
    r->frame = uc.uc_mcontext.regs[29];
    r->link = uc.uc_mcontext.regs[30];
    return true;
#else
    (void)uc;
    (void)r;
    return false;
#endif
}

// A saved return address without what the CPU may have put into its unused
// high bits (ARM's pointer authentication).
uintptr_t code_address(uintptr_t a)
{
#if defined(__aarch64__)
    return a & 0x0000FFFFFFFFFFFFull;
#else
    return a;
#endif
}

constexpr int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};

volatile sig_atomic_t g_in_handler = 0;

void report(int sig, const siginfo_t* info, const ucontext_t* uc)
{
    char name[17] = {0};
    prctl(PR_GET_NAME, name, 0, 0, 0);
    put("\nFATAL: signal ");
    put_dec(sig);
    put(" (");
    put(sigabbrev_np(sig) ? sigabbrev_np(sig) : "?");
    put(") in thread \"");
    put(name);
    put("\" tid ");
    put_dec(static_cast<long>(gettid()));
    if (info && sig != SIGABRT) {
        put(", address ");
        put_hex(reinterpret_cast<uintptr_t>(info->si_addr));
        put(", code ");
        put_dec(info->si_code);
    }
    put("\n");
    load_code_ranges();
    bool pc_is_code = true;
    Registers r;
    if (uc && read_registers(*uc, &r)) {
        put("pc ");
        put_hex(r.pc);
        put(" sp ");
        put_hex(r.sp);
        put(r.link ? " lr " : " bp ");
        put_hex(r.link ? r.link : r.frame);
        put("\n");
        pc_is_code = is_code(r.pc);
        if (!pc_is_code) {
            // A call through a bad pointer: the unwinder cannot start from
            // pc (libgcc reads the code there and faults). The caller's
            // return address is in the link register, or at sp; the stack
            // holds the rest.
            put("pc is not code: a call or jump through a bad pointer\n");
            uintptr_t ret = r.link;
            if (ret || read_memory(r.sp, &ret, sizeof ret)) {
                put("return address (the caller): ");
                put_symbol(code_address(ret));
            }
            put("code addresses on the stack (callers, possibly stale):\n");
            uintptr_t words[512];
            size_t n = sizeof(words) / sizeof(words[0]);
            while (n > 0 && !read_memory(r.sp, words, n * sizeof(uintptr_t)))
                n /= 2;
            int shown = 0;
            for (size_t i = 0; i < n && shown < 48; i++) {
                const uintptr_t w = code_address(words[i]);
                if (!is_code(w))
                    continue;
                put("  sp+");
                put_dec(static_cast<long>(i * sizeof(uintptr_t)));
                put(" ");
                put_symbol(w);
                shown++;
            }
            put("end of stack scan\n");
        }
    }
    if (pc_is_code) {
        put("backtrace:\n");
        void* frames[64];
        const int n = backtrace(frames, 64);
        backtrace_symbols_fd(frames, n, STDERR_FILENO);
        put("end of backtrace\n");
    }
}

void on_fatal(int sig, siginfo_t* info, void* ctx)
{
    // the default action from now on: a second fault (in here, or in
    // another thread) ends the process at once, the report as far as it got
    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    for (const int s : kSignals)
        sigaction(s, &dfl, nullptr);
    if (!g_in_handler) {
        g_in_handler = 1;
        report(sig, info, static_cast<const ucontext_t*>(ctx));
    }
    raise(sig);
}

}  // namespace

void install_crash_handler()
{
    // backtrace() loads libgcc's unwinder on first use, which allocates:
    // do that now, not in the handler
    void* warm[2];
    backtrace(warm, 2);
    // room to run on even after a stack overflow (this thread)
    static char alt[64 * 1024];
    stack_t ss{};
    ss.ss_sp = alt;
    ss.ss_size = sizeof(alt);
    sigaltstack(&ss, nullptr);
    struct sigaction sa{};
    sa.sa_sigaction = on_fatal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (const int s : kSignals)
        sigaction(s, &sa, nullptr);
}

}  // namespace urdp
