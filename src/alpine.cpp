// boot.cpp - direct Linux boot on KVM (no firmware, no bootloader).
// Build: g++ -O2 -std=c++17 -Wall -Wextra -pthread -o boot boot.cpp
// Run:   ./boot vmlinuz-virt initramfs-virt
// Quit:  Ctrl-]

#include <asm/bootparam.h>
#include <fcntl.h>
#include <linux/kvm.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <vector>
#include "virtio_blk.hpp"

static VirtioBlk g_blk;
// ---------------- guest physical memory layout ----------------
constexpr uint64_t kMemSize     = 512ull << 20;  // 512 MiB guest RAM
constexpr uint64_t kGdtAddr     = 0x500;
constexpr uint64_t kBootParams  = 0x7000;        // "zero page"
constexpr uint64_t kPml4        = 0x9000;
constexpr uint64_t kPdpt        = 0xa000;
constexpr uint64_t kPd          = 0xb000;
constexpr uint64_t kCmdline     = 0x20000;
constexpr uint64_t kKernelAddr  = 0x100000;      // 1 MiB
constexpr const char* kCmdlineStr =
    "console=ttyS0 reboot=k panic=1 pci=off noapic "
    "i8042.noaux i8042.nomux i8042.nopnp rdinit=/bin/sh";

static void die(const char* what) { perror(what); std::exit(1); }

static std::vector<uint8_t> read_file(const char* path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { std::fprintf(stderr, "cannot open %s\n", path); std::exit(1); }
    return {std::istreambuf_iterator<char>(f), {}};
}

// ---------------- exit stats (atomic: printed from atexit) ----------------
static std::atomic<uint64_t> g_exit_reason[64];
static std::atomic<uint64_t> g_exits{0};
static std::atomic<uint64_t> g_uart_exits{0};

// ---------------- terminal ----------------
static termios g_old_tty;
static bool g_tty_raw = false;

static void restore_and_report() {
    if (g_tty_raw) tcsetattr(STDIN_FILENO, TCSANOW, &g_old_tty);
    std::fprintf(stderr, "\n---- exit profile ----\n");
    std::fprintf(stderr, "total exits : %llu\n", (unsigned long long)g_exits.load());
    const char* names[64] = {};
    names[KVM_EXIT_IO] = "IO"; names[KVM_EXIT_MMIO] = "MMIO";
    names[KVM_EXIT_HLT] = "HLT"; names[KVM_EXIT_SHUTDOWN] = "SHUTDOWN";
    names[KVM_EXIT_INTR] = "INTR";
    for (int i = 0; i < 64; i++)
        if (auto n = g_exit_reason[i].load())
            std::fprintf(stderr, "  %-10s: %llu\n", names[i] ? names[i] : "other",
                         (unsigned long long)n);
    std::fprintf(stderr, "  (of IO, UART 0x3f8-0x3ff: %llu)\n",
                 (unsigned long long)g_uart_exits.load());
}

static void tty_raw() {
    if (!isatty(STDIN_FILENO)) return;
    tcgetattr(STDIN_FILENO, &g_old_tty);
    termios t = g_old_tty;
    cfmakeraw(&t);
    t.c_oflag |= OPOST | ONLCR;  // keep \n -> \r\n on our side
    tcsetattr(STDIN_FILENO, TCSANOW, &t);
    g_tty_raw = true;
}

// ---------------- minimal 8250 UART on COM1, IRQ 4 ----------------
struct Uart {
    int vm_fd = -1;
    std::mutex mu;
    std::deque<uint8_t> rx;
    uint8_t ier = 0, lcr = 0, mcr = 0, scr = 0, dll = 0x0c, dlm = 0;
    bool thre_pending = false;
    int irq_level = -1;

    // which interrupt (if any) the UART is asserting, as an IIR value
    uint8_t iir_locked() const {
        if ((ier & 0x01) && !rx.empty()) return 0x04;  // received data
        if ((ier & 0x02) && thre_pending) return 0x02; // THR empty
        return 0x01;                                    // none
    }
    void update_irq_locked() {
        int want = (iir_locked() != 0x01) ? 1 : 0;
        if (want == irq_level) return;
        kvm_irq_level irq{};
        irq.irq = 4;
        irq.level = want;
        if (ioctl(vm_fd, KVM_IRQ_LINE, &irq) < 0) perror("KVM_IRQ_LINE");
        irq_level = want;
    }
    void out(uint16_t off, uint8_t v) {
        std::lock_guard<std::mutex> l(mu);
        bool dlab = lcr & 0x80;
        switch (off) {
            case 0:
                if (dlab) { dll = v; break; }
                std::fputc(v, stdout);       // "transmit" instantly
                std::fflush(stdout);
                thre_pending = true;
                break;
            case 1:
                if (dlab) { dlm = v; break; }
                if ((v & 0x02) && !(ier & 0x02)) thre_pending = true;  // enabling THRI fires
                ier = v & 0x0f;
                break;
            case 2: break;                   // FCR: no FIFO emulation
            case 3: lcr = v; break;
            case 4: mcr = v & 0x1f; break;
            case 7: scr = v; break;
            default: break;
        }
        update_irq_locked();
    }
    uint8_t in(uint16_t off) {
        std::lock_guard<std::mutex> l(mu);
        bool dlab = lcr & 0x80;
        uint8_t v = 0xff;
        switch (off) {
            case 0:
                if (dlab) { v = dll; break; }
                v = 0;
                if (!rx.empty()) { v = rx.front(); rx.pop_front(); }
                break;
            case 1: v = dlab ? dlm : ier; break;
            case 2:
                v = iir_locked();
                if (v == 0x02) thre_pending = false;  // reading IIR clears THRE irq
                break;
            case 3: v = lcr; break;
            case 4: v = mcr; break;
            case 5: v = 0x60 | (rx.empty() ? 0 : 0x01); break;  // THRE|TEMT|DR
            case 6:
                if (mcr & 0x10) {  // loopback: kernel probes this
                    v = ((mcr & 0x02) << 3) | ((mcr & 0x01) << 5) |
                        ((mcr & 0x04) << 4) | ((mcr & 0x08) << 4);
                } else {
                    v = 0xb0;      // DCD | DSR | CTS
                }
                break;
            case 7: v = scr; break;
        }
        update_irq_locked();
        return v;
    }
    void push_input(uint8_t c) {
        std::lock_guard<std::mutex> l(mu);
        rx.push_back(c);
        update_irq_locked();
    }
};
static Uart g_uart;

// ---------------- boot setup ----------------
static void setup_page_tables(uint8_t* mem) {
    auto* pml4 = reinterpret_cast<uint64_t*>(mem + kPml4);
    auto* pdpt = reinterpret_cast<uint64_t*>(mem + kPdpt);
    auto* pd   = reinterpret_cast<uint64_t*>(mem + kPd);
    pml4[0] = kPdpt | 0x3;                       // present | writable
    pdpt[0] = kPd | 0x3;
    for (uint64_t i = 0; i < 512; i++)           // identity map 1 GiB with 2 MiB pages
        pd[i] = (i << 21) | 0x83;                // present | writable | PS
}

static void setup_gdt(uint8_t* mem) {
    auto* gdt = reinterpret_cast<uint64_t*>(mem + kGdtAddr);
    gdt[0] = 0;
    gdt[1] = 0;
    gdt[2] = 0x00af9b000000ffffull;  // 0x10: 64-bit code (__BOOT_CS)
    gdt[3] = 0x00cf93000000ffffull;  // 0x18: data        (__BOOT_DS)
}

// Returns the 64-bit entry point.
static uint64_t load_linux(uint8_t* mem, const std::vector<uint8_t>& kernel,
                           const std::vector<uint8_t>& initrd,string &cmdline) {
    if (kernel.size() < 0x1000) { std::fprintf(stderr, "kernel too small\n"); std::exit(1); }
    std::memcpy(mem + kCmdline, cmdline.c_str(), cmdline.size() + 1);
    boot_params bp{};
    // Setup header lives at 0x1f1 in both the file and boot_params.
    size_t hdr_end = 0x202 + kernel[0x201];
    size_t hdr_len = std::min(hdr_end - 0x1f1, sizeof(setup_header));
    std::memcpy(&bp.hdr, kernel.data() + 0x1f1, hdr_len);

    if (bp.hdr.header != 0x53726448) { std::fprintf(stderr, "not a bzImage (no HdrS)\n"); std::exit(1); }
    if (bp.hdr.version < 0x020c)     { std::fprintf(stderr, "boot protocol < 2.12\n"); std::exit(1); }
    if (!(bp.hdr.xloadflags & XLF_KERNEL_64)) { std::fprintf(stderr, "no 64-bit entry\n"); std::exit(1); }

    // Protected-mode kernel follows the real-mode setup sectors.
    unsigned setup_sects = bp.hdr.setup_sects ? bp.hdr.setup_sects : 4;
    size_t pm_off = (setup_sects + 1) * 512;
    size_t pm_len = kernel.size() - pm_off;
    if (kKernelAddr + pm_len > kMemSize) { std::fprintf(stderr, "kernel too big\n"); std::exit(1); }
    std::memcpy(mem + kKernelAddr, kernel.data() + pm_off, pm_len);

    // Command line.
    // std::strcpy(reinterpret_cast<char*>(mem + kCmdline), kCmdlineStr);

    // initramfs: as high as allowed, page aligned.
    uint64_t initrd_max = std::min<uint64_t>(bp.hdr.initrd_addr_max, kMemSize - 1);
    uint64_t initrd_addr = (initrd_max + 1 - initrd.size()) & ~0xfffull;
    if (initrd_addr < kKernelAddr + pm_len) { std::fprintf(stderr, "initrd overlaps kernel\n"); std::exit(1); }
    std::memcpy(mem + initrd_addr, initrd.data(), initrd.size());

    // Fill in what a bootloader would.
    bp.hdr.type_of_loader = 0xff;                // "undefined" loader
    bp.hdr.vid_mode       = 0xffff;              // normal VGA
    bp.hdr.loadflags     |= CAN_USE_HEAP;
    bp.hdr.heap_end_ptr   = 0xfe00;
    bp.hdr.cmd_line_ptr   = kCmdline;
    bp.hdr.ramdisk_image  = static_cast<uint32_t>(initrd_addr);
    bp.hdr.ramdisk_size   = static_cast<uint32_t>(initrd.size());

    // e820: the memory map firmware would normally report.
    bp.e820_entries = 2;
    bp.e820_table[0] = {0x0, 0x9fc00, 1};                          // low RAM
    bp.e820_table[1] = {kKernelAddr, kMemSize - kKernelAddr, 1};   // RAM above 1 MiB

    std::memcpy(mem + kBootParams, &bp, sizeof(bp));

    std::fprintf(stderr, "[vmm] boot proto %x.%02x, kernel %zu bytes @0x%llx, "
                 "initrd %zu bytes @0x%llx\n",
                 bp.hdr.version >> 8, bp.hdr.version & 0xff, pm_len,
                 (unsigned long long)kKernelAddr, initrd.size(),
                 (unsigned long long)initrd_addr);
    return kKernelAddr + 0x200;                  // 64-bit entry = startup_64
}

static void setup_cpu(int kvm, int vcpu) {
    // CPUID: pass through what KVM supports, or the kernel thinks it's on a 486.
    constexpr int kMaxEntries = 256;
    std::vector<uint8_t> buf(sizeof(kvm_cpuid2) + kMaxEntries * sizeof(kvm_cpuid_entry2));
    auto* cpuid = reinterpret_cast<kvm_cpuid2*>(buf.data());
    cpuid->nent = kMaxEntries;
    if (ioctl(kvm, KVM_GET_SUPPORTED_CPUID, cpuid) < 0) die("KVM_GET_SUPPORTED_CPUID");

    bool kvm_sig = false;
    for (uint32_t i = 0; i < cpuid->nent; i++) {
        auto& e = cpuid->entries[i];
        if (e.function == 1) {
            e.ecx |= 1u << 31;          // hypervisor present -> guest checks 0x40000000
            e.ebx &= 0x00ffffff;        // initial APIC ID = 0 (vCPU 0)
        }
        if (e.function == 0x40000000) kvm_sig = true;
    }
    std::fprintf(stderr, "[vmm] KVM PV leaves %s\n", kvm_sig ? "present" : "MISSING");


    if (ioctl(vcpu, KVM_SET_CPUID2, cpuid) < 0) die("KVM_SET_CPUID2");

    kvm_sregs sregs{};
    if (ioctl(vcpu, KVM_GET_SREGS, &sregs) < 0) die("KVM_GET_SREGS");

    kvm_segment code{};
    code.base = 0; code.limit = 0xffffffff; code.selector = 0x10;
    code.type = 11; code.present = 1; code.dpl = 0; code.db = 0;
    code.s = 1; code.l = 1; code.g = 1;

    kvm_segment data = code;
    data.selector = 0x18; data.type = 3; data.db = 1; data.l = 0;

    sregs.cs = code;
    sregs.ds = sregs.es = sregs.fs = sregs.gs = sregs.ss = data;
    sregs.gdt.base = kGdtAddr;
    sregs.gdt.limit = 4 * 8 - 1;

    sregs.cr3  = kPml4;
    sregs.cr4  = 0x20;                           // PAE
    sregs.cr0  = 0x80050033;                     // PG|AM|WP|NE|ET|MP|PE
    sregs.efer = 0x500;                          // LME|LMA
    if (ioctl(vcpu, KVM_SET_SREGS, &sregs) < 0) die("KVM_SET_SREGS");
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <bzImage> <initramfs>\n", argv[0]);
        return 1;
    }
    auto kernel = read_file(argv[1]);
    auto initrd = read_file(argv[2]);

    int kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (kvm < 0) die("open /dev/kvm");
    int vm = ioctl(kvm, KVM_CREATE_VM, 0);
    if (vm < 0) die("KVM_CREATE_VM");

    // Intel needs these two pages reserved for its real-mode tricks.
    if (ioctl(vm, KVM_SET_TSS_ADDR, 0xfffbd000) < 0) die("KVM_SET_TSS_ADDR");
    uint64_t ident = 0xfffbc000;
    if (ioctl(vm, KVM_SET_IDENTITY_MAP_ADDR, &ident) < 0) die("KVM_SET_IDENTITY_MAP_ADDR");

    // In-kernel PIC + IOAPIC + LAPIC, and the PIT timer: Linux needs a clock and interrupts.
    if (ioctl(vm, KVM_CREATE_IRQCHIP, 0) < 0) die("KVM_CREATE_IRQCHIP");
    kvm_pit_config pit{};
    pit.flags = KVM_PIT_SPEAKER_DUMMY;
    if (ioctl(vm, KVM_CREATE_PIT2, &pit) < 0) die("KVM_CREATE_PIT2");

    auto* mem = static_cast<uint8_t*>(mmap(nullptr, kMemSize, PROT_READ | PROT_WRITE,
                                           MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    if (mem == MAP_FAILED) die("mmap guest memory");
    kvm_userspace_memory_region region{};
    region.slot = 0;
    region.guest_phys_addr = 0;
    region.memory_size = kMemSize;
    region.userspace_addr = reinterpret_cast<uint64_t>(mem);
    if (ioctl(vm, KVM_SET_USER_MEMORY_REGION, &region) < 0) die("KVM_SET_USER_MEMORY_REGION");

        
    string cmdline = kCmdlineStr;
    if (argc >= 4) {
        if (!g_blk.open(argv[3], vm, mem, kMemSize)) return 1;
        char dev[64];
        std::snprintf(dev, sizeof(dev), " virtio_mmio.device=4K@0x%llx:%u",
                      (unsigned long long)VirtioBlk::kBase, VirtioBlk::kIrq);
        cmdline += dev;
    }

    setup_gdt(mem);
    setup_page_tables(mem);
    uint64_t entry = load_linux(mem, kernel, initrd,cmdline);

    int vcpu = ioctl(vm, KVM_CREATE_VCPU, 0);
    if (vcpu < 0) die("KVM_CREATE_VCPU");
    int run_size = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (run_size < 0) die("KVM_GET_VCPU_MMAP_SIZE");
    auto* run = static_cast<kvm_run*>(mmap(nullptr, run_size, PROT_READ | PROT_WRITE,
                                           MAP_SHARED, vcpu, 0));
    if (run == MAP_FAILED) die("mmap kvm_run");

    setup_cpu(kvm, vcpu);
    kvm_regs regs{};
    regs.rip = entry;
    regs.rsi = kBootParams;                      // boot protocol: RSI -> boot_params
    regs.rflags = 0x2;
    if (ioctl(vcpu, KVM_SET_REGS, &regs) < 0) die("KVM_SET_REGS");

    g_uart.vm_fd = vm;
    tty_raw();
    std::atexit(restore_and_report);

    // stdin -> UART RX. Ctrl-] quits.
    std::thread([] {
        uint8_t c;
        while (read(STDIN_FILENO, &c, 1) == 1) {
            if (c == 0x1d) std::exit(0);
            g_uart.push_input(c);
        }
    }).detach();

    for (;;) {
        if (ioctl(vcpu, KVM_RUN, 0) < 0) {
            if (errno == EINTR) continue;
            die("KVM_RUN");
        }
        g_exits++;
        if (run->exit_reason < 64) g_exit_reason[run->exit_reason]++;

        switch (run->exit_reason) {
            case KVM_EXIT_IO: {
                auto* data = reinterpret_cast<uint8_t*>(run) + run->io.data_offset;
                uint16_t port = run->io.port;
                for (uint32_t i = 0; i < run->io.count; i++, data += run->io.size) {
                    if (port >= 0x3f8 && port <= 0x3ff) {
                        g_uart_exits++;
                        if (run->io.direction == KVM_EXIT_IO_OUT) g_uart.out(port - 0x3f8, *data);
                        else *data = g_uart.in(port - 0x3f8);
                    } else if (port == 0x64 && run->io.direction == KVM_EXIT_IO_OUT && *data == 0xfe) {
                        std::fprintf(stderr, "\n[vmm] guest requested reboot\n");
                        return 0;
                    } else if (run->io.direction == KVM_EXIT_IO_IN) {
                        std::memset(data, 0xff, run->io.size);  // no device here
                    }
                }
                break;
            }
            case KVM_EXIT_HLT:
                std::fprintf(stderr, "\n[vmm] guest halted\n");
                return 0;
            case KVM_EXIT_SHUTDOWN:
                std::fprintf(stderr, "\n[vmm] guest shutdown / triple fault\n");
                return 0;
            case KVM_EXIT_FAIL_ENTRY:
                std::fprintf(stderr, "\n[vmm] FAIL_ENTRY hw reason 0x%llx\n",
                    (unsigned long long)run->fail_entry.hardware_entry_failure_reason);
                return 1;
            case KVM_EXIT_INTERNAL_ERROR:
                std::fprintf(stderr, "\n[vmm] INTERNAL_ERROR suberror %u\n", run->internal.suberror);
                return 1;
            case KVM_EXIT_MMIO:
                if (g_blk.contains(run->mmio.phys_addr))
                    g_blk.mmio(run->mmio.phys_addr, run->mmio.data, run->mmio.len, run->mmio.is_write);
                else if (!run->mmio.is_write)
                    std::memset(run->mmio.data, 0xff, sizeof(run->mmio.data));
                break;
            default:
                std::fprintf(stderr, "\n[vmm] unhandled exit %u\n", run->exit_reason);
                return 1;
        }
    }
}
