# igpu-iommu-autoflush

Host kernel module, separate from the reset ROM. **Experimental.** Tested on a
Ryzen 9 9950X3D host; compiles for Linux 6.18.68 and 7.3.9.

On a 9950X3D host, after a VM stop/start the host logs `IO_PAGE_FAULT` for the iGPU (1002:13c0)
once the Windows driver is running. The addresses are correctly mapped in the IOMMU page table, and
flushing the IOMMU and device translation caches stopped the faults. The root cause is not known.

The module listens for IOMMU faults of the iGPU. While a VM owns it, the module flushes those caches
0.2 s after a fault, at most once per second and 60 times per VM start. It changes no mappings. It does
not flush for 2 s after the iGPU changes owner, to stay clear of VM shutdown. A short burst of faults at
VM start is still expected, because that is what triggers it.

## Try it

With the VM shut down:

    make
    sudo insmod igpu_iommu_autoflush.ko

Use the VM, then check the log; unload with `sudo rmmod igpu_iommu_autoflush`:

    sudo journalctl -k | grep -E 'IO_PAGE_FAULT|autoflush'

## Install with DKMS

Needs `dkms` and the headers of your kernels. Installs for every kernel that has headers, loads the
module now and at every boot:

    sudo ./install.sh

To remove everything: `sudo ./uninstall.sh`. After changing the source, uninstall and install again.

If it causes trouble at boot, add `module_blacklist=igpu_iommu_autoflush` to the kernel command line.
