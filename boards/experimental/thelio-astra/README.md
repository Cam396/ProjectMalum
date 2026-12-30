# System76 Thelio Astra

Experimental, and **not started on the machine yet**: the loader, the EL2 stub and the packer have only run together in QEMU, with a small test program in the kernel's place.
They are made from the parts that start macOS on this machine in [macos-on-ampere](https://github.com/geerlingguy/macos-on-ampere). What this board shares with others
that have an Ampere Altra is in [`drivers/experimental/altra/`](../../../drivers/experimental/altra/README.md).

| | |
|---|---|
| For | Thelio Astra with an Ampere Altra Max with 128 cores, of which macOS gets 32, and 512 GB |
| Serial console | The BMC's serial over LAN, 115,200 baud 8N1 |
| Needs | Linux on another drive, for the steps below and as the way back |

**Nothing on the macOS drive is changed.** macOS sees a write-protected drive, and besides that the driver only sends commands on a short list to it
([`nvme_read_only.hpp`](../../../core/kext/nvme_read_only.hpp)). Other drives are left alone.

## Build

Describe the machine first, on it, in Linux. `lspci -D | grep -i nvme` lists the drives; take the one with macOS on it:

```bash
sudo python3 drivers/experimental/altra/boot/altra_machine.py --nvme 0000:01:00.0 > machine.json
```

Without `--nvme` the kernel starts and waits for a disk. Do this again if a card or the firmware changes. The loader refuses a payload that doesn't fit the machine, and the driver a
root port that isn't the one in the file.

The rest can be done anywhere. Apple's files first, as in [core/kernel/README.md](../../../core/kernel/README.md): `build/work/vma2_arm64_e.img`, the translated kernel with the EL1
shim, and `DeviceTree.vma2macosap.bin`. Then, in the top folder:

```bash
mkdir -p build/work/thelio-astra
mv machine.json build/work/thelio-astra/
python3 core/kext/build_malum_kext.py --board thelio-astra --experimental \
    --kc-out build/work/thelio-astra/kernel.img
python3 boards/experimental/thelio-astra/boot/pack_thelio_astra.py
boards/experimental/thelio-astra/boot/build_loader.sh
```

That makes `payload.bin` and `MalumAltra.efi` in `build/work/thelio-astra/`. Apple's kernel is in the payload, so don't give it to others.

## Start

Copy both files to `EFI/malum/` on the EFI partition of the Linux drive, and add the loader to UEFI's list once, without changing the order (here the partition is
`/dev/nvme1n1p1`):

```bash
sudo efibootmgr --create-only --disk /dev/nvme1n1 --part 1 --label Malum --loader '\EFI\malum\MalumAltra.efi'
```

`sudo efibootmgr --bootnext` with the number that this shows starts it at the next restart only. After that, or if the machine is switched off and on, Linux is back.
