# Surface Laptop Ultra GPU carveout on Ubuntu

The Surface Laptop Ultra's firmware can omit two NVIDIA GPU carveouts from the EFI memory map. The stock driver then fails during display setup and the laptop can reset. This is the same GPU workaround used on Omarchy, packaged for an opt-in Ubuntu hardware test. See [NVIDIA issue #1458](https://github.com/NVIDIA/open-gpu-kernel-modules/issues/1458) for the failure and [Omarchy PR #15888](https://github.com/omacom/omarchy/pull/15888) for the second owner's test with the stock driver.

The module targets the Microsoft Surface Laptop Ultra with the 4 GiB display carveout layout. The layout needs to match the original firmware evidence. The module refuses other DMI models, RAM overlaps, existing memmaps, and unexpected adjacent memory sections. The source compiled against Canonical's Ubuntu 26.04 arm64 `7.0.0-1025-nvidia` 4 KiB headers. Booting that kernel and using the module on the Surface still need hardware verification. Canonical's [RTX Spark compatibility table](https://ubuntu.com/docs/nvidia-workstation/how-to/rtx-spark/#laptop-compatibility) does not list this Surface.

## Build and stage

From this directory, with `dpkg-deb` available:

```sh
./build-deb ./n1x-carveout-memmap-dkms_1.1-1_arm64.deb
```

On a Surface test system, use a recovery boot with NVIDIA blocked and keep a known-good boot entry available. With the matching Ubuntu kernel headers installed, stage and build the module for that test kernel:

```sh
sudo apt install ./n1x-carveout-memmap-dkms_1.1-1_arm64.deb
sudo dkms add n1x-carveout-memmap/1.1
sudo dkms build n1x-carveout-memmap/1.1 -k "$(uname -r)"
sudo dkms install n1x-carveout-memmap/1.1 -k "$(uname -r)"
```

Installing the package only stages the source. NVIDIA loading and boot configuration require separate action. Before permitting NVIDIA to load in the test session, load `n1x_carveout_memmap` explicitly and verify two successful memmap messages in the kernel log. If loading fails, stay on the recovery path. A modprobe soft dependency alone can let NVIDIA proceed after a failed carveout load. Keep the helper loaded for the entire boot if NVIDIA has used it. Test removal from the recovery session with NVIDIA blocked:

```sh
sudo dkms remove n1x-carveout-memmap/1.1 --all
sudo apt remove n1x-carveout-memmap-dkms
```
