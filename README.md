<p align="center">
  <img src="docs/logo.svg" alt="cypher" width="640">
</p>

<p align="center">
  <b>A toy KVM hypervisor written from scratch in C++ to learn how virtual machines really work.</b><br>
  Real-mode guests → direct Linux boot → an emulated UART → virtio-blk → PCI.
</p>

<p align="center">
  <img alt="language" src="https://img.shields.io/badge/C%2B%2B-17%2F20-00599C">
  <img alt="kvm" src="https://img.shields.io/badge/KVM-x86__64-14b8a6">
  <img alt="guest" src="https://img.shields.io/badge/guest-Alpine%203.23-0D597F">
  <img alt="status" src="https://img.shields.io/badge/status-learning%20project-orange">
</p>

---

## What is this?

`cypher` is a small virtual machine monitor (VMM) built directly on the Linux KVM API, with no QEMU and no libraries. It grew one step at a time:

1. A 16-bit real-mode guest that prints over a serial port, used to measure the cost of a VM exit.
2. Booting a real Linux kernel **without firmware or a bootloader**, by implementing the Linux x86 boot protocol.
3. Emulating an 8250 UART for an interactive console, with input interrupts.
4. A **virtio-blk** disk over virtio-mmio, enough to mount an Alpine root filesystem and persist writes.
5. *(in progress)* A **PCI bus** with a toy GPU device, as groundwork for understanding GPU passthrough.

Every device is implemented by hand, and every guest access that leaves the CPU is a VM exit that lands in this code. The exit profile printed at shutdown shows exactly where they went.

## Features
̌
| Area | What's implemented |
|---|---|
| CPU setup | Long mode from the first instruction: GDT, identity-mapped page tables, CR0/CR4/EFER, CPUID passthrough with the hypervisor bit |
| Boot | Linux x86 boot protocol: bzImage parsing, `boot_params` (zero page), e820 map, kernel command line, initramfs placement |
| Interrupts and timers | In-kernel PIC/IOAPIC/LAPIC (`KVM_CREATE_IRQCHIP`), PIT (`KVM_CREATE_PIT2`), kvm-clock in the guest |
| Console | 8250/16450 UART on COM1 (`0x3f8`, IRQ 4) with loopback probe support, raw-mode terminal, Ctrl-] to quit |
| Storage | virtio-mmio v2 transport, virtio-blk (read/write/flush/get-id), split virtqueue, bounds-checked descriptor handling |
| PCI | Config mechanism #1 (`0xCF8`/`0xCFC`), host bridge, toy GPU with BAR sizing and MMIO registers |
| Observability | Per-reason exit counters, UART/virtio/PCI breakdown, requests-per-notify ratio |

## Architecture

```mermaid
flowchart LR
    subgraph Guest["Guest (Alpine Linux 6.18)"]
        K[kernel] --> D1[8250 serial driver]
        K --> D2[virtio_blk]
        K --> D3[PCI core]
    end
    subgraph KVM["KVM (host kernel)"]
        E[VM exits]
        I[irqchip / PIT / kvm-clock]
    end
    subgraph VMM["cypher (userspace)"]
        L[KVM_RUN loop]
        U[UART]
        B[virtio-blk]
        P[PCI bus + toy GPU]
    end
    D1 -- "port I/O 0x3f8" --> E
    D2 -- "MMIO 0xd0000000" --> E
    D3 -- "port I/O 0xCF8/0xCFC" --> E
    E --> L
    L --> U & B & P
    B -- "pread / pwrite" --> IMG[(alpine.img)]
    U -- "KVM_IRQ_LINE irq 4" --> I
    B -- "KVM_IRQ_LINE irq 5" --> I
```

Guest physical memory layout used by the Linux loader:

| Address | Contents |
|---|---|
| `0x500` | GDT (`0x10` = 64-bit code, `0x18` = data) |
| `0x7000` | `boot_params` (zero page) |
| `0x9000`–`0xb000` | PML4 / PDPT / PD (1 GiB identity map, 2 MiB pages) |
| `0x20000` | kernel command line |
| `0x100000` | protected-mode kernel (entry `0x100200`) |
| top of RAM | initramfs |
| `0xd0000000` | virtio-mmio register window (4 KiB) |
| `0xe0000000` | toy GPU BAR0 (4 KiB) |

## Repository layout

```
src/
  main.cpp          # stage 1: minimal VMM for flat real-mode guests
  alpine.cpp        # stages 2-3: Linux direct boot, UART, devices
  virtio_blk.hpp    # virtio-mmio + virtio-blk device
  pci.hpp           # PCI bus, host bridge, toy GPU
  kvm.hpp, fd.hpp   # small RAII helpers
guest/
  hello*.asm        # real-mode test guests
  initramfs/init    # optional custom /init (banner + auto-boot)
```

Large guest files (kernel, initramfs, disk image) are **not** committed. See [Getting the guest files](#getting-the-guest-files).

## Requirements

- Linux host with KVM (`/dev/kvm`, nested virtualization works but exits cost ~10x more)
- `g++` with C++17, `nasm`, `linux-libc-dev` (for `asm/bootparam.h`)
- For guest files: `wget`, `squashfs-tools`, `cpio`, `e2fsprogs`

```bash
sudo apt install -y g++ nasm linux-libc-dev wget squashfs-tools cpio e2fsprogs
```

## Getting the guest files

All of these come from Alpine Linux 3.23 and are rebuilt locally.

```bash
BASE=https://dl-cdn.alpinelinux.org/alpine/v3.23/releases/x86_64
wget $BASE/netboot/vmlinuz-virt
wget $BASE/netboot/initramfs-virt
wget $BASE/netboot/modloop-virt
curl -s $BASE/latest-releases.yaml | grep minirootfs      # find the current file name
wget $BASE/alpine-minirootfs-3.23.X-x86_64.tar.gz          # use the name from above
```

### `initramfs-ext4`: Alpine's initramfs plus the ext4 module

Alpine's netboot initramfs has no ext4 driver. The kernel unpacks concatenated cpio archives in order, so we append a small one containing ext4 and its dependencies.

```bash
KVER=6.18.60-0-virt                       # must match vmlinuz-virt
unsquashfs -d modloop modloop-virt
M=modloop/modules/$KVER
line=$(grep -E '/ext4\.ko[^:]*:' $M/modules.dep); echo "$line"

mkdir -p extra/usr/lib/modules/$KVER
for f in $(echo "$line" | tr -d ':'); do
  mkdir -p extra/usr/lib/modules/$KVER/$(dirname $f)
  cp $M/$f extra/usr/lib/modules/$KVER/$f
done
cp $M/modules.* extra/usr/lib/modules/$KVER/

# optional: custom /init with banner + automatic switch_root
cp guest/initramfs/init extra/init && chmod +x extra/init

(cd extra && find usr $( [ -f init ] && echo init ) | cpio -o -H newc | gzip) > ext4.cpio.gz
cat initramfs-virt ext4.cpio.gz > initramfs-ext4
```

> **Note:** Alpine 3.23 uses a merged `/usr`, so `/lib` is a symlink to `usr/lib`. Put modules under `usr/lib/modules`. An archive containing a real `lib/` directory replaces the symlink, breaks the musl loader, and the guest panics with `Failed to execute /bin/sh (error -2)`.

### `alpine.img`: the root disk

```bash
mkdir rootfs && sudo tar -xzf alpine-minirootfs-*.tar.gz -C rootfs
# optional: tools for benchmarking (the guest has no network)
sudo cp /etc/resolv.conf rootfs/etc/resolv.conf
sudo chroot rootfs /sbin/apk add --no-cache fio
sudo mkfs.ext4 -F -d rootfs alpine.img 1G
sudo chown $USER alpine.img
```

## Build

```bash
nasm -f bin guest/hello1.asm -o hl.bin
g++ -O2 -std=c++17 -o hello-vmm src/main.cpp
g++ -O2 -std=c++17 -Wall -Wextra -pthread -o kvmm src/alpine.cpp
```

## Running it

Quit any stage with **Ctrl-]**. The VMM prints an exit profile on the way out.

### Stage 1: measure a VM exit

```bash
./hello-vmm hl.bin
```

The guest prints two lines over port `0x3f8`, hammers port `0x80` 100,000 times, then halts. Expect exactly **100,070 exits**. Wall time ÷ exits gives the cost of one exit to userspace and back (about 1–4 µs on bare metal, about 25 µs nested).

### Stage 2: Linux with only an initramfs

Requires `rdinit=/bin/sh` in `kCmdlineStr` (otherwise Alpine's `/init` looks for boot media and panics).

```bash
./kvmm vmlinuz-virt initramfs-virt
```

```sh
/bin/busybox mount -t proc proc /proc && /bin/busybox --install -s
mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
cat /proc/interrupts      # IRQ 4 = our UART, IRQ 0 = in-kernel PIT
```

Everything runs from RAM, so nothing persists.

### Stage 3: Linux on a virtio-blk root disk

```bash
./kvmm vmlinuz-virt initramfs-ext4 alpine.img
```

Passing a disk image enables virtio-blk and appends `virtio_mmio.device=4K@0xd0000000:5` to the kernel command line.

With `rdinit=/bin/sh`, mount by hand:

```sh
/bin/busybox mount -t proc proc /proc && /bin/busybox --install -s
mount -t sysfs sys /sys; mount -t devtmpfs dev /dev
modprobe virtio_blk && modprobe ext4
mkdir -p /newroot && mount /dev/vda /newroot
exec switch_root /newroot /bin/sh
```

With the custom `/init` (and `rdinit=` removed from the command line), all of that happens automatically after the banner.

Check that writes reach the host:

```sh
echo "hello from my own hypervisor" > /root/persist.txt && sync
```
```bash
sudo debugfs -R 'cat /root/persist.txt' alpine.img
```

### Poking the PCI bus (toy GPU)

Remove `pci=off` from the command line, then in the guest:

```sh
lspci                                   # 00:01.0 Class 0302: 1234:c1f0
devmem 0xe0000000 32                    # REG_ID       -> 0xC1F00001
devmem 0xe0000004 32 0xdeadbeef         # REG_SCRATCH
devmem 0xe0000004 32                    # -> 0xDEADBEEF
```

## Reading the exit profile

```
---- exit profile ----
total exits : 80907
  IO        : 80680
  MMIO      : 227
  (of IO, UART 0x3f8-0x3ff: 40626)
virtio-blk  : ... notifies, ... requests (x.xx req/notify)
pci         : ... config-port exits, ... BAR exits
```

- **UART exits** cost about one exit per character, which is why serial consoles are slow.
- **virtio-blk MMIO exits** are a few hundred for an entire boot, mount and `sync`, because data moves through shared-memory virtqueues and only the doorbell exits.
- **req/notify > 1** means the guest batched several requests behind one doorbell.

## Lessons learned the hard way

- **Forgot `KVM_SET_USER_MEMORY_REGION`** → `exit_reason 0` (`KVM_EXIT_UNKNOWN`) on the first instruction fetch.
- **No hypervisor CPUID bit** → the guest thinks it's bare metal, fails to calibrate the TSC against the PIT, and hangs. Setting `CPUID.1:ECX[31]` enables kvm-clock.
- **`int` for guest addresses** → `0xd0000000` sign-extends to `0xffffffffd0000000`, the kernel gets a bogus `virtio_mmio.device=`, and MMIO lands in the wrong handler (`Wrong magic value 0xffffffff`).
- **`int*` for guest memory** → every pointer offset is 4x too large. Device code needs exact-width types (`uint8_t*`, `uint64_t`).
- **Never trust the guest:** descriptor chains can loop, buffers can point outside RAM. Bounds-check everything (see PwnEscape-style bugs).
- **16-bit ring indices wrap:** `last_avail` must be `uint16_t`, or the device spins forever after 65,535 requests.

## Roadmap

- [ ] `ioeventfd` + `irqfd` + a worker thread for virtio-blk (no userspace exit on the doorbell)
- [ ] fio benchmarks: naive vs ioeventfd, and QEMU IDE vs virtio-blk on the same image
- [ ] Toy GPU: memslot-backed VRAM BAR, DMA engine, compute, interrupts, guest kernel driver
- [ ] virtio-pci with MSI-X
- [ ] Multiple vCPUs (MP table, per-vCPU threads, device locking)
- [ ] Rewrite in Rust

## References

- [Virtqueues and virtio ring: how the data travels](https://www.redhat.com/en/blog/virtqueues-and-virtio-ring-how-data-travels), Red Hat
- [Implementing a virtio-blk driver in my own OS](https://brennan.io/2020/03/22/sos-block-device/), Stephen Brennan
- [Disk I/O: Operating System in 1,000 Lines](https://1000os.seiya.me/en/15-virtio-blk)
- [ToyVMM: booting Alpine on a Rust VMM](https://aztecher.github.io/en/02-6_toyvmm_implementation.html)
- [Toying with virtio](https://blog.memzero.de/toying-with-virtio/)
- [The Linux/x86 boot protocol](https://docs.kernel.org/arch/x86/boot.html)
- [KVM API documentation](https://docs.kernel.org/virt/kvm/api.html)

---

<p align="center"><sub>Built for learning by <a href="https://github.com/jokestax">@jokestax</a>. Not for production use.</sub></p>
