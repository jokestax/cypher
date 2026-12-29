// #include <chrono>
// #include <cstdio>
// #include <map>
// #include <fstream>
// #include <iostream>
// #include <iterator>
// #include <vector>

// #include "kvm.hpp"

// namespace {

// constexpr uint64_t kGuestRamSize = 2 * 1024 * 1024;   // 2 MiB is plenty for now
// constexpr uint64_t kLoadAddr     = 0x1000;            // where the guest image goes
// constexpr uint16_t kCom1         = 0x3f8;             // serial data register
// constexpr uint16_t kCom1Lsr      = kCom1 + 5;         // line status register

// std::vector<uint8_t> read_file(const char* path) {
//     std::ifstream f(path, std::ios::binary);
//     if (!f) throw std::runtime_error(std::string("cannot open ") + path);
//     return {std::istreambuf_iterator<char>(f), {}};
// }

// void setup_real_mode(const Vcpu& vcpu, uint64_t entry) {
//     kvm_sregs s = vcpu.get_sregs();
//     for (kvm_segment* seg : {&s.cs, &s.ds, &s.es, &s.fs, &s.gs, &s.ss}) {
//         seg->base = 0;
//         seg->selector = 0;
//     }
//     vcpu.set_sregs(s);

//     kvm_regs r{};
//     r.rip = entry;
//     r.rsp = 0x8000;      // a stack, in case the guest wants one
//     r.rflags = 0x2;      // bit 1 is reserved and must be 1; IF=0, DF=0
//     vcpu.set_regs(r);
// }

// void handle_io(kvm_run* run) {
//     auto* data = reinterpret_cast<uint8_t*>(run) + run->io.data_offset;
//     const auto& io = run->io;

//     if (io.direction == KVM_EXIT_IO_OUT && io.port == kCom1 && io.size == 1) {
//         std::fwrite(data, 1, io.count, stdout);
//         std::fflush(stdout);
//         return;
//     }
//     if (io.direction == KVM_EXIT_IO_IN && io.port == kCom1Lsr && io.size == 1) {
//         // Report "transmitter empty" so guests that poll the LSR before writing don't spin.
//         for (uint32_t i = 0; i < io.count; ++i) data[i] = 0x60;
//         return;
//     }
//     std::fprintf(stderr, "[kvmm] unhandled I/O %s port=0x%x size=%u count=%u\n",
//                  io.direction == KVM_EXIT_IO_OUT ? "out" : "in",
//                  io.port, io.size, io.count);
//     if (io.direction == KVM_EXIT_IO_IN)
//         std::memset(data, 0xff, static_cast<size_t>(io.size) * io.count);  // floating bus
// }

// void dump_regs(const Vcpu& vcpu) {
//     kvm_regs r = vcpu.get_regs();
//     std::fprintf(stderr, "  rip=0x%llx rsp=0x%llx rax=0x%llx rflags=0x%llx\n",
//                  r.rip, r.rsp, r.rax, r.rflags);
// }

// const char* exit_name(uint32_t r) {
//     switch (r) {
//     case KVM_EXIT_IO:             return "IO";
//     case KVM_EXIT_HLT:            return "HLT";
//     case KVM_EXIT_MMIO:           return "MMIO";
//     case KVM_EXIT_SHUTDOWN:       return "SHUTDOWN";
//     case KVM_EXIT_FAIL_ENTRY:     return "FAIL_ENTRY";
//     case KVM_EXIT_INTR:           return "INTR";
//     case KVM_EXIT_INTERNAL_ERROR: return "INTERNAL_ERROR";
//     default:                      return "OTHER";
//     }
// }

// struct ExitStats {
//     std::map<uint32_t, uint64_t> count;
//     std::chrono::nanoseconds in_guest{0};   // time inside KVM_RUN (guest + kernel)
//     std::chrono::nanoseconds in_vmm{0};     // time handling exits in userspace

//     void print() const {
//         uint64_t total = 0;
//         for (auto& [r, n] : count) total += n;
//         std::fprintf(stderr, "[kvmm] %llu userspace exits\n", static_cast<unsigned long long>(total));
//         for (auto& [r, n] : count)
//             std::fprintf(stderr, "         %-14s %llu\n", exit_name(r), static_cast<unsigned long long>(n));
//         std::fprintf(stderr, "[kvmm] time in KVM_RUN: %lld us, in VMM: %lld us\n",
//                      static_cast<long long>(in_guest.count() / 1000),
//                      static_cast<long long>(in_vmm.count() / 1000));
//     }
// };

// int run_loop(const Vcpu& vcpu) {
//     using clock = std::chrono::steady_clock;
//     kvm_run* run = vcpu.run();
//     ExitStats stats;

//     for (;;) {
//         auto t0 = clock::now();
//         vcpu.enter();
//         auto t1 = clock::now();
//         stats.in_guest += t1 - t0;
//         stats.count[run->exit_reason]++;
//         struct Timer {                         // adds handler time on scope exit
//             ExitStats& s; clock::time_point t;
//             ~Timer() { s.in_vmm += clock::now() - t; }
//         } timer{stats, t1};

//         switch (run->exit_reason) {
//         case KVM_EXIT_IO:
//             handle_io(run);
//             break;

//         case KVM_EXIT_HLT:
//             std::fprintf(stderr, "[kvmm] guest halted\n");
//             stats.print();
//             return 0;

//         case KVM_EXIT_MMIO:
//             std::fprintf(stderr, "[kvmm] unhandled MMIO %s addr=0x%llx len=%u\n",
//                          run->mmio.is_write ? "write" : "read",
//                          run->mmio.phys_addr, run->mmio.len);
//             break;

//         case KVM_EXIT_SHUTDOWN:
//             std::fprintf(stderr, "[kvmm] guest shutdown (triple fault?)\n");
//             dump_regs(vcpu);
//             stats.print();
//             return 1;

//         case KVM_EXIT_FAIL_ENTRY:
//             std::fprintf(stderr, "[kvmm] VM entry failed, hw reason=0x%llx\n",
//                          run->fail_entry.hardware_entry_failure_reason);
//             return 1;

//         case KVM_EXIT_INTERNAL_ERROR:
//             std::fprintf(stderr, "[kvmm] KVM internal error, suberror=%u\n",
//                          run->internal.suberror);
//             dump_regs(vcpu);
//             return 1;

//         case KVM_EXIT_INTR:
//             break;   // interrupted by a signal; just re-enter

//         default:
//             std::fprintf(stderr, "[kvmm] unexpected exit reason %u\n", run->exit_reason);
//             dump_regs(vcpu);
//             return 1;
//         }
//     }
// }

// }

// int main(int argc, char** argv) {
//     if (argc != 2) {
//         std::fprintf(stderr, "usage: %s <guest.bin>\n", argv[0]);
//         return 2;
//     }

//     try {

//         auto image = read_file(argv[1]);
//         GuestMemory ram(0, kGuestRamSize);
//         ram.write(kLoadAddr, image);


//         Kvm kvm;
//         Vm vm = kvm.create_vm();
//         vm.add_memory(0, ram);

//         Vcpu vcpu = vm.create_vcpu(0);
//         setup_real_mode(vcpu, kLoadAddr);
//         return run_loop(vcpu);
//     } catch (const std::exception& e) {
//         std::fprintf(stderr, "[kvmm] error: %s\n", e.what());
//         return 1;

//     }
// }

#include <fcntl.h>
#include <linux/kvm.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <vector>
#include<bits/stdc++.h>
using namespace std;



int main(int argc, char** argv) {
    

    ifstream f(argv[1], std::ios::binary);
    vector<uint8_t> image((std::istreambuf_iterator<char>(f)), {});

    int vm_memory = 0x10000;
    int load_addr = 0x1000;

    int kvm = open("/dev/kvm",O_RDWR | O_CLOEXEC);

    cout<<(ioctl(kvm,KVM_GET_API_VERSION,0))<<"\n";

    int vm = ioctl(kvm,KVM_CREATE_VM,0);


    // ask for memory
    void *mem = mmap(nullptr,vm_memory,PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

    memcpy(static_cast<uint8_t*>(mem) + load_addr, image.data(), image.size());


    kvm_userspace_memory_region region{};
    region.guest_phys_addr=0;
    region.slot=0;
    region.memory_size=vm_memory;
    region.userspace_addr=(int64_t)mem;
    ioctl(vm, KVM_SET_USER_MEMORY_REGION, &region);
    int vcpu = ioctl(vm,KVM_CREATE_VCPU,0);
    int run_size = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0);

    auto* run = (kvm_run*)(mmap(nullptr, run_size, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu, 0));


    kvm_sregs sregs{};
    ioctl(vcpu,KVM_GET_SREGS,&sregs);
    sregs.cs.base=0;
    sregs.cs.selector=0;
    ioctl(vcpu,KVM_SET_SREGS,&sregs);

    kvm_regs regs{};
    regs.rip = load_addr;
    regs.rflags = 0x2;
    ioctl(vcpu, KVM_SET_REGS, &regs);
    int exits=0;


    using clk = std::chrono::steady_clock;
    std::map<const char*, uint64_t> by_reason;
    std::map<uint16_t, uint64_t> by_port;
    uint64_t run_ns = 0;
    auto wall_start = clk::now();

    for(;;){


        auto t0 = ioctl(vcpu,KVM_RUN,0);
        exits++;

        switch (run->exit_reason){
            case KVM_EXIT_IO: {
                by_port[run->io.port]++;
                auto* data = reinterpret_cast<uint8_t*>(run) + run->io.data_offset;
                if (run->io.direction == KVM_EXIT_IO_OUT && run->io.port == 0x3f8) {
                    std::fwrite(data, run->io.size, run->io.count, stdout);  // count>1 on REP OUTSB
                    std::fflush(stdout);
                } else if (run->io.port == 0x80) {
                    // benchmark port: do nothing
                } else if (run->io.direction == KVM_EXIT_IO_IN) {
                    std::memset(data, 0xff, size_t(run->io.size) * run->io.count);
                } else {
                    std::fprintf(stderr, "[vmm] unhandled OUT port 0x%x\n", run->io.port);
                }
                continue;
            }
            case KVM_EXIT_HLT:
                goto done;
            case KVM_EXIT_SHUTDOWN:
                std::fprintf(stderr, "[vmm] guest triple-faulted\n");
                goto done;
            case KVM_EXIT_FAIL_ENTRY:
                std::fprintf(stderr, "[vmm] FAIL_ENTRY hw reason 0x%llx\n",
                    (unsigned long long)run->fail_entry.hardware_entry_failure_reason);
                return 1;
            case KVM_EXIT_INTERNAL_ERROR:
                std::fprintf(stderr, "[vmm] INTERNAL_ERROR suberror %u\n", run->internal.suberror);
                return 1;
            default:
                std::fprintf(stderr, "[vmm] unexpected exit %u\n", run->exit_reason);
                return 1;
        }

    }

    done:
    {
        double wall_ms = std::chrono::duration<double, std::milli>(clk::now() - wall_start).count();
        std::printf("\n---- exit profile ----\n");
        std::printf("total exits      : %llu\n", (unsigned long long)exits);
        for (auto& [name, n] : by_reason)
            std::printf("  %-14s : %llu\n", name, (unsigned long long)n);
        for (auto& [port, n] : by_port)
            std::printf("  port 0x%-6x : %llu\n", port, (unsigned long long)n);
        std::printf("wall time        : %.2f ms\n", wall_ms);
        std::printf("avg KVM_RUN trip : %.0f ns\n", double(run_ns) / double(exits));
    }
    return 0;
}
