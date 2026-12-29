#include <cerrno>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

inline int check(int ret, const char* what) {
    if (ret < 0) throw std::system_error(errno, std::generic_category(), what);
    return ret;
}

class Fd {
    public:
        Fd() = default;
        explicit Fd(int fd): fd_(fd) {}
        ~Fd(){ reset(); }

        Fd(const Fd&) = delete;
        Fd& operator=(const Fd&) = delete;
        Fd(Fd&& o) noexcept: fd_(o.fd_){ o.fd_ = -1; }
        Fd& operator=(Fd&& o) noexcept {
            if (this != &o) { reset(); fd_ = std::exchange(o.fd_, -1); }
            return *this;
        }
        int get() const { return fd_; }

        template <typename... Args>
        int ioctl(unsigned long req, const char* what, Args... args) const {
            int r;
            do { r = ::ioctl(fd_, req, args...); } while (r < 0 && errno == EINTR);
            return check(r, what);
        }

    private:
        int fd_ = -1;
    void reset(){
        if(fd_>= 0){
            ::close(fd_);
            fd_ = -1;
        }
    }
};


class Mapping {
public:
    Mapping() = default;
    Mapping(void* addr, size_t len) : addr_(addr), len_(len) {}
    ~Mapping() { reset(); }

    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    Mapping(Mapping&& o) noexcept
        : addr_(std::exchange(o.addr_, nullptr)), len_(std::exchange(o.len_, 0)) {}
    Mapping& operator=(Mapping&& o) noexcept {
        if (this != &o) {
            reset();
            addr_ = std::exchange(o.addr_, nullptr);
            len_ = std::exchange(o.len_, 0);
        }
        return *this;
    }

    static Mapping anonymous(size_t len) {
        void* addr = ::mmap(nullptr, len, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (addr == MAP_FAILED) {
            throw std::system_error(errno, std::generic_category(),
                                    "mmap anonymous");
        }
        return Mapping(addr, len);
    }

    static Mapping shared_fd(const Fd& fd, size_t len) {
        void* p = ::mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
        if (p == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "mmap fd");
        return {p, len};
    }

    void* data() const { return addr_; }
    size_t size() const { return len_; }


    private:
    void* addr_ = nullptr;
    int len_=0;

    void reset(){
        if(addr_!=nullptr){
            ::munmap(addr_, len_);
            addr_ = nullptr;
            len_ = 0;
        }
    }
};
