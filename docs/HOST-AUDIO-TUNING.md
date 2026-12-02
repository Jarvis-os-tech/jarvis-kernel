# JARVIS OS Host Audio & Boot Tuning Guide

This document records the companion host-level configuration needed alongside
`linux-jarvisos 1:1.0-3` to eliminate Intel Alder Lake SOF XRUNs, follower
resyncs, P-core throttling, and zram reclaim stalls.

## 1. Kernel Boot Parameters (`/etc/default/limine`)

Add the following parameters to `KERNEL_CMDLINE[default]`:

```text
threadirqs snd_hda_intel.power_save=0
```

- `threadirqs` activates `CONFIG_IRQ_FORCED_THREADING=y` so high-rate `i915`,
  `xhci_hcd`, and `nvme` interrupts become preemptible threaded handlers instead
  of hard-preempting PipeWire RT threads.
- Optional IPC4 test (after backing up working UKI): add `snd_sof.ipc_type=1`
  to evaluate SOF IPC4 (`intel/sof-ipc4/adl/sof-adl.ri`) and finer-grained DMA
  position reporting; revert if ALC236 jack or DMIC routing misbehaves.

Regenerate the UKI after editing `/etc/default/limine`:

```bash
sudo limine-mkinitcpio
```

## 2. Modprobe Configuration (`/etc/modprobe.d/99-jarvis-audio.conf`)

```ini
# Force Intel SOF DSP selection and prevent competing AVS probes on 8086:51c8
options snd_intel_dspcfg dsp_driver=3
blacklist snd_soc_avs

# Disable HDA codec/controller power-save sleep delays (0 = off)
options snd_hda_intel power_save=0 power_save_controller=N
```

## 3. Udev Audio Runtime PM Rules (`/etc/udev/rules.d/99-jarvis-audio-pm.rules`)

```udev
# Disable runtime PM autosuspend on Intel Alder Lake Audio DSP & ALC236 codec
ACTION=="add|change", SUBSYSTEM=="pci", KERNELS=="0000:00:1f.3", ATTR{power/control}="on"
ACTION=="add|change", SUBSYSTEM=="hdaudio", KERNEL=="ehdaudio0D0", ATTR{power/control}="on"
```

Apply without rebooting:

```bash
sudo udevadm control --reload-rules
sudo udevadm trigger -s pci -s hdaudio
```

## 4. Virtual Memory Watermarks (`/etc/sysctl.d/zz-jarvis-memory.conf`)

Use `zz-` so this file sorts after `/etc/sysctl.d/99-omarchy-sysctl.conf`
(`vm.swappiness=150`), avoiding `swap_cluster_alloc_table` `order:0` page
allocation stalls on 7.4 GiB RAM + zram while keeping `pipewire` / `jarvis-voice`
un-swapped:

```ini
vm.swappiness = 60
vm.min_free_kbytes = 131072
```

Apply immediately:

```bash
sudo sysctl --system
```

## 5. Ananicy-Cpp Audio Rules (`/etc/ananicy.d/00-default/jarvis-voice.rules`)

Include `pw-cli` cleanly under `LowLatency_RT` alongside `pipewire`,
`wireplumber`, `pw-record`, and `pw-play`:

```json
{"name": "pipewire", "type": "LowLatency_RT"}
{"name": "pipewire-pulse", "type": "LowLatency_RT"}
{"name": "wireplumber", "type": "LowLatency_RT"}
{"name": "pw-record", "type": "LowLatency_RT"}
{"name": "pw-play", "type": "LowLatency_RT"}
{"name": "pw-cli", "type": "LowLatency_RT"}
```

## 6. PipeWire ALSA/SOF Quantum Floor (User Session)

Intel Alder Lake SOF (`snd_sof_pci_intel_tgl`) hits XRUNs when PipeWire negotiates quanta below 256 samples (5.33 ms at 48 kHz). Alongside the kernel HDA/SOF settings and `JARVIS-OS`'s WebRTC AEC FTZ/DAZ denormal guard, configure a 512-sample minimum quantum in `~/.config/pipewire/pipewire.conf.d/99-jarvis-audio.conf` (kept in sync with `JARVIS-OS/config/pipewire/99-jarvis-audio.conf`):

```ini
context.properties = {
    default.clock.min-quantum = 512
}
```

Reload user audio services after creating or modifying this drop-in:

```bash
systemctl --user restart pipewire wireplumber
```

## 7. Package Upgrade Workflow (After Building & KVM Verification)

```bash
sudo pacman -U \
  "out/linux-jarvisos-1:1.0-3-x86_64.pkg.tar.zst" \
  "out/linux-jarvisos-headers-1:1.0-3-x86_64.pkg.tar.zst"
```

After rebooting into the updated UKI, verify:

- `uname -r` reports `7.3.7-3-jarvisos1.0`
- `cat /proc/cmdline` includes `threadirqs`
- `cat /sys/module/module/parameters/sig_enforce` reports `Y`
- `pw-top` runs cleanly with zero sustained XRUN `ERR` growth
