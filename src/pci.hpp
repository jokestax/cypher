#pragma once

#include <cstring>
#include <algorithm>
#include<atomic>
#include <cstdint>
using namespace std;


class PciFunction {


    public:
        struct Bar {
            uint64_t size =0;
            uint32_t flags =0;
            uint32_t addr =0;
        };

        virtual ~PciFunction() = default;

        virtual void bar_read(int bar,uint64_t off,uint8_t* data,uint32_t len) {
            (void)bar; (void)off;
            memset(data, 0xff, len);
        }

        virtual void bar_write(int bar,uint64_t off,uint8_t* data,uint32_t len) {
            (void)bar; (void)off; (void)data; (void)len;
        }

        bool mem_enabled() const { return cfg_[0x04] & 0x02; }
        const Bar& bar(int i) const { return bars_[i]; }

        uint32_t cfg_read(uint32_t reg,uint32_t len) {
            if(reg>=0x10 && reg <0x28){
                int i = int((reg-0x10)/4);
                uint32_t v = bar_value(i);
                uint32_t shift = (reg&3)*8;
                return len==4?v:(v>>shift)&((1u<<(len*8))-1);
            }
            uint32_t v = 0;
            memcpy(&v, cfg_ + reg, len);
            return v;
        }

        void cfg_write(uint32_t reg,uint32_t val,uint32_t len){
            if (reg >= 0x10 && reg < 0x28) {     
                if (len != 4 || (reg & 3)) return;
                Bar& b = bars_[(reg - 0x10) / 4];
                if (!b.size) return;
                b.addr = val & ~uint32_t(b.size - 1) & ~0xfu;    
                return;
            }

            if (reg == 0x04 && len >= 2) {                      
                uint16_t cmd = uint16_t(val) & 0x0547;       
                std::memcpy(cfg_ + 0x04, &cmd, 2);
                return;
            }
            if (reg == 0x3c && len == 1) { cfg_[0x3c] = uint8_t(val); return; } 
        }


    protected:
        Bar bars_[6];
        uint8_t cfg_[256] = {};

        void set16(uint32_t off,uint16_t v) {
            memcpy(cfg_+off,&v,2);
        }
        void set_ids(uint16_t vendor, uint16_t device, uint32_t class_code, uint8_t rev = 1) {
            set16(0x00, vendor);
            set16(0x02, device);
            cfg_[0x08] = rev;
            cfg_[0x09] = uint8_t(class_code);          // prog-if
            cfg_[0x0a] = uint8_t(class_code >> 8);     // subclass
            cfg_[0x0b] = uint8_t(class_code >> 16);    // base class
            cfg_[0x0e] = 0x00;                         // header type 0, single function
            set16(0x2c, vendor);                       // subsystem vendor
            set16(0x2e, device);                       // subsystem id
            cfg_[0x3d] = 0;                            // no interrupt pin (yet)
            cfg_[0x3c] = 0xff;
        }


    private:
        uint32_t bar_value(int i) {
            const Bar& b = bars_[i];
            return b.size ? (b.addr | b.flags) : 0;
        }

};


class PciHostBridge : public PciFunction {
    public:
        PciHostBridge() { set_ids(0x1b36, 0x0008, 0x060000); }
};

class ToyGpu : public PciFunction {

    public:
        static constexpr uint16_t kVendor = 0x1234;
        static constexpr uint16_t kDevice = 0xc1f0;
        static constexpr uint32_t kBar0Base = 0xe0000000;
        static constexpr uint32_t kBar0Size = 0x1000;             
        static constexpr uint32_t kId = 0xc1f00001; 
        
        enum : uint64_t { REG_ID = 0x00, REG_SCRATCH = 0x04, REG_STATUS = 0x08 };

        ToyGpu() {
            set_ids(kVendor, kDevice, 0x030200);                 
            bars_[0] = Bar{kBar0Size, 0x0, kBar0Base};          
            set16(0x04, 0x0002);                                  
        }

        atomic<uint64_t> reg_reads{0},reg_writes{0};

        void bar_read(int bar,uint64_t off,uint8_t* data,uint32_t len) {
            reg_reads.fetch_add(1);
            uint32_t v = 0xffffffff;
            if (bar == 0) {
                switch (off & ~3ull) {
                    case REG_ID:      v = kId; break;
                    case REG_SCRATCH: v = scratch_; break;
                    case REG_STATUS:  v = 0; break;
                    default:          v = 0; break;
                }
            }
            v >>= uint32_t(off & 3) * 8;
            memset(data, 0, len);
            memcpy(data, &v, min<uint32_t>(len, 4));

        }

        void bar_write(int bar,uint64_t off,uint8_t* data,uint32_t len){
            reg_writes.fetch_add(1);
            if (bar != 0 || len != 4) return;
             uint32_t v;
            std::memcpy(&v, data, 4);
            if (off == REG_SCRATCH) scratch_ = v;
        }
    
    private:
        uint32_t scratch_ =0;
};


class PciBus {
    public:
        atomic<int> cfg_accesses{0},bar_accesses{0};

        static bool is_cfg_port(int port){
            return port>=0xcf8 && port<=0xcff;
        }

        void add(int slot,PciFunction *f){
            if(slot>=0&&slot<32){
                slots_[slot]=f;
            }
        }

        void io(uint16_t port, uint8_t* data, uint32_t size, bool is_write) {
            cfg_accesses.fetch_add(1);
            if(port<0xcfc){
                uint32_t shift = (port-0xcf8) * 8;
                if(is_write){
                    uint32_t v =0;
                    memcpy(&v,data,size);
                    uint32_t mask = (size==4)? 0xffffffffu: ((1<< (size * 8))-1) << shift;
                    addr_ = (addr_ & ~mask) | ((v << shift) & mask);
                } else {
                    uint32_t v = addr_ >> shift;
                    memcpy(data,&v,size);
                }
                return;
            }

            PciFunction* f = selected();
            uint32_t reg = (addr_ & 0xfc) + (port-0xcfc);
            if(!f || reg+size > 256) {
                if(!is_write) memset(data,0xff,size);
                return;
            }
            if(is_write){
                uint32_t v =0;
                memcpy(&v,data,size);
                f->cfg_write(reg,v,size);
            } else {
                uint32_t v = f->cfg_read(reg, size);
                memcpy(data,&v,size);
            }

        }

        bool mmio(uint64_t addr, uint8_t* data, uint32_t len, bool is_write) {
            for(auto it:slots_){
                if(!it || !it->mem_enabled()) continue;

                for(int i=0;i<6;i++){
                    auto &b = it->bar(i);
                    if(addr>=b.addr && addr+len <= uint64_t(b.addr) + b.size){
                        bar_accesses.fetch_add(1);
                        if(is_write) it->bar_write(i,addr-b.addr,data,len);
                        else it->bar_read(i,addr-b.addr,data,len);
                        return true;
                    }
                }
            }
            return false;
        }

    private: 
        uint32_t addr_ = 0;
        PciFunction* slots_[33] = {};

        PciFunction* selected() {
            if (!(addr_ & 0x80000000u)) return nullptr;        
            uint32_t bus  = (addr_ >> 16) & 0xff;
            uint32_t dev  = (addr_ >> 11) & 0x1f;
            uint32_t func = (addr_ >> 8) & 0x7;
            if (bus != 0 || func != 0) return nullptr;
            return slots_[dev];

        }
};
