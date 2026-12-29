#include <fcntl.h>
#include <linux/kvm.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace std;


class VirtioBlk {
    public:
        static const uint64_t kBase = 0xd0000000;
        static const uint64_t kSize  = 0x1000;
        static const uint32_t kIrq   = 5;
        int kQueueMax = 256;

        atomic<int> mmio_exits{0},notifies{0},requests{0},bytes_read{0},bytes_written{0},irqs{0};

        bool open(char *path,int vm_fd,uint8_t *mem,int mem_size){
            disk_fd_ = ::open(path,O_RDWR|O_CLOEXEC);
            struct stat st{};
            fstat(disk_fd_,&st);
            disk_bytes_ = static_cast<uint64_t>(st.st_size);
            vm_fd_ = vm_fd;
            mem_ = mem;
            mem_size_ = mem_size;
            uint64_t sectors = disk_bytes_/512;
            memcpy(config_, &sectors, 8); 
            fprintf(stderr, "[vmm] virtio-blk: %s, %llu MiB @0x%llx irq %u\n", path,
                     (unsigned long long)(disk_bytes_ >> 20),
                     (unsigned long long)kBase, kIrq);
            return true;
        }   

        bool enabled(){
            return disk_fd_ >= 0;
        }

        bool contains(uint64_t a) { return enabled() && a >= kBase && a < kBase + kSize; }


        void mmio(int addr,uint8_t* data,int len,bool is_write){
            mmio_exits++;

            int off = addr-kBase;
            if(off >= 0x100){
                int c = off-0x100;
                if(!is_write){
                    memset(data,0,len);
                    if (c < sizeof(config_)) memcpy(data, config_ + c, std::min<uint64_t>(len, sizeof(config_) - c));
                }
                return;
            }

            if(is_write){
                int v=0;
                memcpy(&v,data,min(len,4));
                write_reg(off,v);
            } else {    
                int v = read_reg(off);
                memcpy(data,&v,min(len,4));
            }


        }


    private:
        int kMagic=0x74726976;
        int kDeviceIdBlock=2;
        uint64_t kFeatVersion1 = 1ull << 32; 
        int kFeatFlush    = 1ull << 9;
        int kDescNext = 1, kDescWrite = 2;
        int dev_feat_sel_=0,queue_sel_=0,drv_feat_sel_=0;
        int int_status_=0;
        int status_=0;
        int drv_features_=0;
        int irq_level_=0;
        int vm_fd_ = -1, disk_fd_ = -1;
        uint8_t* mem_ = nullptr;                                   // 87
        int mem_size_=0,disk_bytes_=0;
        uint8_t config_[64] = {};
        static const int kBlkIn = 0, kBlkOut = 1, kBlkFlush = 4, kBlkGetId = 8;
        int kOk = 0, kIoErr = 1, kUnsupp = 2;

        struct Queue {
            int num=0;
            bool ready=false;
            int desc=0,avail=0,used=0;
            uint16_t last_avail=0;
        } q_;

        struct Desc {
            uint64_t addr;
            uint32_t len;
            uint16_t flags;
            uint16_t next;
        };

        struct UsedElem {
            int id;
            int len;
        };

        void set_irq(int level) {
            if (level == irq_level_) return;
            kvm_irq_level irq{};
            irq.irq = kIrq;
            irq.level = level;
            if (vm_fd_ >= 0 && ioctl(vm_fd_, KVM_IRQ_LINE, &irq) < 0) perror("KVM_IRQ_LINE blk");
            irq_level_ = level;
            if (level) irqs++;
        }

        void reset() {
            status_ = dev_feat_sel_ = drv_feat_sel_ = queue_sel_ = int_status_ = 0;
            drv_features_ = 0;
            q_ = Queue{};
            set_irq(0);
        }

        void write_reg(int off,int v){
            bool q0 = (queue_sel_ == 0);
            switch (off) {
                case 0x014: dev_feat_sel_ = v; break;
                case 0x020:
                    if (drv_feat_sel_ == 0) drv_features_ = (drv_features_ & ~0xffffffffull) | v;
                    else if (drv_feat_sel_ == 1) drv_features_ = (drv_features_ & 0xffffffffull) | (uint64_t(v) << 32);
                    break;
                case 0x024: drv_feat_sel_ = v; break;
                case 0x030: queue_sel_ = v; break;
                case 0x038: if (q0 && v <= kQueueMax && v && !(v & (v - 1))) q_.num = v; break;
                case 0x044: if (q0) q_.ready = (v == 1); break;
                case 0x050: notifies++; if (v == 0) process_queue(); break;   // the doorbell
                case 0x064: int_status_ &= ~v; if (!int_status_) set_irq(0); break;
                case 0x070: if (v == 0) reset(); else status_ = v; break;
                case 0x080: if (q0) q_.desc  = (q_.desc  & ~0xffffffffull) | v; break;
                case 0x084: if (q0) q_.desc  = (q_.desc  & 0xffffffffull) | (uint64_t(v) << 32); break;
                case 0x090: if (q0) q_.avail = (q_.avail & ~0xffffffffull) | v; break;
                case 0x094: if (q0) q_.avail = (q_.avail & 0xffffffffull) | (uint64_t(v) << 32); break;
                case 0x0a0: if (q0) q_.used  = (q_.used  & ~0xffffffffull) | v; break;
                case 0x0a4: if (q0) q_.used  = (q_.used  & 0xffffffffull) | (uint64_t(v) << 32); break;
                default: break;
            }

        }

        int read_reg(int off) {
            switch(off) {
                case 0x000: return kMagic;
                case 0x004: return 2;                               // virtio-mmio v2
                case 0x008: return kDeviceIdBlock;
                case 0x00c: return 0x554d4551;                      // vendor id
                case 0x010: {
                    uint64_t f = kFeatVersion1 | kFeatFlush;
                    return dev_feat_sel_ == 0 ? uint32_t(f) : dev_feat_sel_ == 1 ? uint32_t(f >> 32) : 0;
                }
                case 0x034: return queue_sel_ == 0 ? kQueueMax : 0;
                case 0x044: return queue_sel_ == 0 ? q_.ready : 0;
                case 0x060: return int_status_;
                case 0x070: return status_;
                case 0x0fc: return 0;                               // config generation
                default:    return 0;
            }
        }

        uint8_t* gpa(uint64_t addr, uint64_t len) {                
            if (len > mem_size_ || addr > mem_size_ - len) return nullptr;
            return mem_ + addr;
        }

        void process_queue(){
            if(!q_.ready || q_.num ==0) return;
            int n=q_.num;

            auto *desc = (Desc*)(gpa(q_.desc,16ull*n));
            uint8_t* avail = gpa(q_.avail,4+2ull*n);
            uint8_t* used = gpa(q_.used,4+8ull*n);

            auto* avail_idx  = reinterpret_cast<volatile uint16_t*>(avail + 2);
            auto* avail_ring = reinterpret_cast<uint16_t*>(avail + 4);
            auto* used_idx   = reinterpret_cast<volatile uint16_t*>(used + 2);
            auto* used_ring  = reinterpret_cast<UsedElem*>(used + 4);

            bool any = false;
            uint16_t uidx = *used_idx;
            for (;;) {
                uint16_t aidx = *avail_idx;
                std::atomic_thread_fence(std::memory_order_acquire);
                if (q_.last_avail == aidx) break;
                while (q_.last_avail != aidx) {
                    uint16_t head = avail_ring[q_.last_avail % n];
                    uint32_t written = handle_request(desc, n, head);
                    used_ring[uidx % n] = UsedElem{head, written};
                    uidx++;
                    q_.last_avail++;
                    any = true;
                }
            }
            if (!any) return;
            std::atomic_thread_fence(std::memory_order_release);
            *used_idx = uidx;
            int_status_ |= 1;                       // "used buffer notification"
            set_irq(1);
        }

        int handle_request(Desc* table,int n,int head){
            requests++;
            Desc chain[kQueueMax];
            int count=0,i=head;
            while(true){
                if (i >= n || count >= n) return 0;
                chain[count++] = table[i];
                if (!(table[i].flags & kDescNext )) break;
                i = table[i].next;
            }

            Desc& hd = chain[0];
            Desc& sd = chain[count-1];

            uint8_t* hdr = gpa(hd.addr,16);
            uint8_t* st = gpa(sd.addr,1);

            uint32_t type;
            uint64_t sector;
            uint8_t status = kOk;
            uint32_t written = 0;

            memcpy(&type,hdr,4);
            memcpy(&sector,hdr+8,8);
            uint64_t pos = sector * 512;


            for(int k=1;k<count-1;k++){
                Desc &d= chain[k];
                uint8_t* buf=gpa(d.addr,d.len);
                

                switch(type){

                    case kBlkIn:
                        if(!full_io(true,buf,d.len,pos)){
                            status = kIoErr;
                            break;
                        }
                        pos += d.len; written += d.len; bytes_read += d.len;
                        break;

                    case kBlkOut:
                        if(!full_io(false,buf,d.len,pos)){
                            status = kIoErr; break;
                        }
                        pos += d.len; bytes_written += d.len;
                        break;
                    case kBlkGetId: {
                        const char id[] = "kvmm-virtio-blk";
                        uint32_t l = std::min<uint32_t>(d.len, sizeof(id));
                        std::memset(buf, 0, d.len);
                        std::memcpy(buf, id, l);
                        written += d.len;
                        break;
                    }
                    case kBlkFlush: break;
                    default: status = kUnsupp; break;
                }
            }

             if (type == kBlkFlush && status == kOk && fdatasync(disk_fd_) < 0) status = kIoErr;

            *st = status;              
            return written + 1;



        }

         bool full_io(bool read,uint8_t* buf,int len,int off){
                while(len){
                    ssize_t r = read?pread(disk_fd_, buf, len, off):pwrite(disk_fd_, buf, len, off);
                    if(r<=0) { perror(read ? "pread" : "pwrite"); return false; }
                    buf+=r;
                    len-=r;
                    off+=r;
                }
                return true;
            }
};

