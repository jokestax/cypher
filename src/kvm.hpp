#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>

#include <fcntl.h>
#include <linux/kvm.h>

#include "fd.hpp"


class GuestMemory {
public: 
    GuestMemory(uint64_t gpa_base, size_t size)
        : base_(gpa_base), mem_(Mapping::anonymous(size)) {}
    
    uint64_t base() const { return base_; }
    size_t size() const { return mem_.size(); }
    uint8_t* host_ptr() const { return static_cast<uint8_t*>(mem_.data()); }

     uint8_t* translate(uint64_t gpa, size_t len) const {
        if (gpa < base_) throw std::out_of_range("gpa below guest RAM");
        uint64_t off = gpa - base_;
        if (off > size() || len > size() - off) throw std::out_of_range("gpa range outside guest RAM");
        return host_ptr() + off;
    }

    void write(uint64_t gpa, std::span<const uint8_t> bytes) const {
        std::memcpy(translate(gpa, bytes.size()), bytes.data(), bytes.size());
    }

private:
    uint64_t base_;
    Mapping mem_;

};


class Vcpu {
public:
    Vcpu(Fd fd, size_t run_size)
        : fd_(std::move(fd)), run_map_(Mapping::shared_fd(fd_, run_size)) {}

    kvm_run* run() const { return static_cast<kvm_run*>(run_map_.data()); }

    kvm_regs get_regs() const { kvm_regs r{}; fd_.ioctl(KVM_GET_REGS, "KVM_GET_REGS", &r); return r; }
    void set_regs(const kvm_regs& r) const { fd_.ioctl(KVM_SET_REGS, "KVM_SET_REGS", &r); }
    kvm_sregs get_sregs() const { kvm_sregs s{}; fd_.ioctl(KVM_GET_SREGS, "KVM_GET_SREGS", &s); return s; }
    void set_sregs(const kvm_sregs& s) const { fd_.ioctl(KVM_SET_SREGS, "KVM_SET_SREGS", &s); }

     void enter() const {
        if (::ioctl(fd_.get(), KVM_RUN, 0) < 0) {
            if (errno == EINTR || errno == EAGAIN) return;   // signal; caller loops
            throw std::system_error(errno, std::generic_category(), "KVM_RUN");
        }
    }

private:
    Fd fd_;
    Mapping run_map_;
};

class Vm {
public:
    Vm(Fd fd, size_t vcpu_mmap_size) : fd_(std::move(fd)), vcpu_mmap_size_(vcpu_mmap_size) {
        fd_.ioctl(KVM_SET_TSS_ADDR, "KVM_SET_TSS_ADDR", 0xfffbd000UL);
    }

    void add_memory(uint32_t slot, const GuestMemory& mem) const {
        kvm_userspace_memory_region region{};
        region.slot = slot;
        region.guest_phys_addr = mem.base();
        region.memory_size = mem.size();
        region.userspace_addr = reinterpret_cast<uint64_t>(mem.host_ptr());
        fd_.ioctl(KVM_SET_USER_MEMORY_REGION, "KVM_SET_USER_MEMORY_REGION", &region);
    }

    Vcpu create_vcpu(unsigned long id) const {
        return Vcpu(Fd(fd_.ioctl(KVM_CREATE_VCPU, "KVM_CREATE_VCPU", id)), vcpu_mmap_size_);
    }

private:
    Fd fd_;
    size_t vcpu_mmap_size_;
};

class Kvm {
public:
    Kvm() : fd_(check(::open("/dev/kvm", O_RDWR | O_CLOEXEC), "open /dev/kvm")) {
        int ver = fd_.ioctl(KVM_GET_API_VERSION, "KVM_GET_API_VERSION", 0);
        if (ver != KVM_API_VERSION)
            throw std::runtime_error("unexpected KVM API version " + std::to_string(ver));
        if (!fd_.ioctl(KVM_CHECK_EXTENSION, "KVM_CHECK_EXTENSION", KVM_CAP_USER_MEMORY))
            throw std::runtime_error("KVM_CAP_USER_MEMORY not supported");
    }

    Vm create_vm() const {
        auto mmap_size = static_cast<size_t>(
            fd_.ioctl(KVM_GET_VCPU_MMAP_SIZE, "KVM_GET_VCPU_MMAP_SIZE", 0));
        return Vm(Fd(fd_.ioctl(KVM_CREATE_VM, "KVM_CREATE_VM", 0UL)), mmap_size);
    }

private:
    Fd fd_;
};
