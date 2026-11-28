# UMDos

[![Version](https://img.shields.io/badge/version-v2.6.112-blue)](VERSION)
[![License](https://img.shields.io/badge/license-GPL--2.0-green)](LICENSE)
[![Platform](https://img.shields.io/badge/platform-x86%20%7C%20BIOS%20%2B%20UEFI-lightgrey)](docs/boot-map.md)

**An independent, from-scratch operating system by
[Universal Micro Devices](https://github.com/Universal-Micro-Devices).**

Built with pure C and NASM assembly — no Linux, no GRUB, no borrowed kernel.
UMDos rejects bloated black boxes and drives the hardware directly: our own
boot chain, our own kernel, our own VFS, our own shell, our own UI.

> "We believe the foundation of computing must remain absolutely free and open."
> Licensed under **GPL-2.0** — see [LICENSE](LICENSE).

---

## Current version

| Item | Value |
|---|---|
| Version | `v2.6.112` (release) |
| Baseline | `v2.6.112-dev.17` |
| Focus | P19–P22 — `/proc` + version consistency, `.umpkg` app packages, AC'97 audio, test matrix/release split |
| Boot chain | Legacy BIOS (4-stage) **and** UEFI (dual-track), hybrid ISO |
| Arch | x86, 32-bit protected mode to 64-bit long-mode kernel |

This is the first tagged release. It ships in two editions that are built from
the same source snapshot:

| Edition | Contents | Accounts |
|---|---|---|
| **public** `v2.6.112` | full tree, including `installer/` (graphical setup wizard) | `user` (renameable) + `administrator` |
| **base** `v2.6.11` | no `installer/` (build fails if it appears), boots straight to the system | `administrator` only |

## Prebuilt images

Ready-to-boot binaries for this release are in [`images/v2.6.112/`](images/v2.6.112/):

| File | Use |
|---|---|
| `UMDos public v2.6.112.iso` | El Torito hybrid CD (Legacy BIOS + UEFI), system |
| `UMDos installer v2.6.112.iso` | standalone graphical installer CD (Legacy BIOS only) |
| `UMDos v2.6.112 floppy.img` | 1.44MB floppy boot image |
| `UMDos v2.6.112 hdd.img` | 16MB hard-disk image (installed system) |

The previous snapshot (`v2.6.112-dev.15`) is kept under `images/dev15/`, and
`v2.6.112-dev.8` under `images/dev8/` for reference. Phase notes are indexed in
[`docs/README.md`](docs/README.md).

## Highlights

- **P19 — `/proc` and one version string everywhere.** `build.py` injects
  `src/kernel/version.h` from `VERSION`; image names, boot log, login screen,
  desktop "About" and `/proc/version` all read it.
- **P20 — `.umpkg` application packages.** Minimal package format plus
  `tools/mkpkg.py`, an `/apps` platform in the kernel, and a sample hello app.
- **P21 — AC'97 audio.** Driver plus the `audio_write` syscall and WAV playback.
- **USB HID.** UHCI host controller driver with HID boot-protocol keyboard and
  mouse support, alongside the existing PS/2 path.
- **UEFI + BIOS on one ISO.** The same image boots through the 4-stage legacy
  chain or through `EFI/BOOT/BOOTX64.EFI`; the UEFI path is verified under OVMF.
- **AHCI on real emulated hardware.** Read/write verified on a QEMU AHCI
  controller, with port-reset/retry recovery and out-of-range detection.
- **Reproducible release split.** `tools/final_release.py` derives the `base`
  and `public` snapshots from one dev tree and records fingerprints and
  manifests (see [`docs/release-split.md`](docs/release-split.md)).

## Feature set

- 4-stage legacy boot chain (`boot` -> `loader` -> `head` -> kernel) plus a
  UEFI loader in `efi/`
- Freestanding C kernel: GDT / IDT / IRQ, paging and heap, SMP (APIC +
  trampoline), per-CPU data
- Preemptive tasks, syscalls, user mode with its own libc (`user/`)
- VFS and a FAT-like filesystem generator (`fsgen.py`), persistence
- ATA PIO **and** AHCI drivers, PCI enumeration, ACPI tables
- UHCI USB 1.1 with HID boot keyboard/mouse; AC'97 audio out
- SHA-256 / SHA-3 authentication, multi-user support
- Text console, graphics mode with bitmap fonts, classic-DOS-style UI + shell
- Full-screen text editor (find / replace / paste / indent)
- `.umpkg` application packages with an `/apps` platform

## Repository layout

```
.
├── build.py            # staged build -> floppy/hdd images -> El Torito ISO
├── fsgen.py            # generates the filesystem image used by the kernel
├── VERSION             # single source of truth for the version string
├── src/                # 16-bit stage assembly + 64-bit C kernel
│   ├── boot.asm  loader.asm  head.asm  firstmain.asm  nextmain.asm
│   ├── inc/            # 16-bit helpers: disk, io, vga, serial, sha256, fonts
│   └── kernel/         # kmain, gdt, idt, isr, irq, mem, smp, proc, task,
│                       # syscall, vfs, fs, dev, ata, ahci, usb_uhci, pci,
│                       # acpi, gfx, term, sh, ui, auth, sec, pkg, audio,
│                       # sha256, sha3, user, libk
├── user/               # user-mode programs and their minimal libc
├── installer/          # graphical setup wizard (Legacy BIOS)
├── efi/                # UEFI loader and FAT image tooling
├── tools/              # build helpers, emulator, per-phase test scripts
├── docs/               # phase notes, roadmap, audit, boot map, release docs
├── assets/             # logo and installer icons
└── images/             # prebuilt images per snapshot
```

## Build

Requirements: `nasm`, `python3`, `pycdlib`, and a freestanding-capable C compiler
(`pip install ziglang`, used as `python -m ziglang cc`).

```sh
python build.py                   # floppy + hdd + ISO
python tools/build_installer.py   # installer ISO
```

Outputs land in the repository root; the prebuilt copies live in
`images/v2.6.112/`.

## Run (QEMU)

```sh
# floppy, serial on stdout
qemu-system-x86_64 -m 512M \
  -drive format=raw,file="UMDos v2.6.112 floppy.img",if=floppy \
  -serial stdio

# CD, Legacy BIOS
qemu-system-x86_64 -m 512M -cdrom "UMDos public v2.6.112.iso" -boot d -serial stdio

# CD, UEFI (OVMF 4MB = edk2-i386-vars.fd + edk2-x86_64-code.fd)
qemu-system-x86_64 -m 256M -machine q35 -cpu qemu64 \
  -cdrom "UMDos public v2.6.112.iso" -vga std -serial stdio \
  -drive if=pflash,format=raw,file=OVMF-4MB.fd

# dual-disk AHCI
qemu-system-x86_64 -m 512M -device ahci,id=ahci \
  -drive id=d0,file="UMDos v2.6.112 hdd.img",if=none,format=raw \
  -device ide-hd,drive=d0,bus=ahci.0 \
  -drive id=d1,file="UMDos v2.6.112 floppy.img",if=none,format=raw \
  -device ide-hd,drive=d1,bus=ahci.1 -serial stdio

# graphical installer (prepare a blank disk first)
qemu-img create -f raw disk.img 64M
qemu-system-x86_64 -m 512M -cdrom "UMDos installer v2.6.112.iso" \
  -hda disk.img -boot d
```

## Tests

```sh
python tools/test_all.py          # full suite
python tools/test_p20.py          # P20 package / /apps assertions
python tools/test_p21.py          # P21 audio assertions
python tools/qemu_smoke.py        # QEMU boot smoke test
python tools/uefi_smoke.py        # UEFI/OVMF boot smoke test
python tools/verify_iso.py        # ISO boot-record checks
python tools/verify_manifest.py   # full-tree SHA-256 manifest check
```

Acceptance scope is tracked in [`docs/test-matrix.md`](docs/test-matrix.md) and
[`docs/verification.md`](docs/verification.md).

## Known limitations

1. **The installer is not merged into the system ISO.** The release ships two
   images (system + installer) instead of one boot menu; this is a known gap,
   recorded in [`docs/release-split.md`](docs/release-split.md).
2. **The installer is Legacy BIOS only** — it has no UEFI boot path, and it
   supports ATA/AHCI disks only.
3. **The un-installed system ISO uses the development fallback credentials.**
   Do not treat that image as a configured system; install it, or change
   `/config/auth` yourself.
4. **`base` is a structural split, not a feature trim.** Its `src/` still
   contains the B-part code (ACPI/SMP/AHCI/USB/proc/umpkg/audio).
5. Builds are only reproducible at the same absolute path and `VERSION`: the
   compile-time path and version string end up in the ELF/debug info.
6. Input is still 8042 polling (IRQ1/IRQ12 are not enabled); q35 ATAPI drives
   are not picked up by the AHCI driver and fall back to ATA PIO.

## Docs

Design notes for every phase are in [`docs/`](docs/) — see the index at
[`docs/README.md`](docs/README.md) for `p3-p4.md` ... `p21.md`,
`roadmap.md`, `boot-map.md`, `audit.md`, `classic-ui.md` and friends.
The notes are Chinese-language working documents, kept as written.

## License

GPL-2.0. See [LICENSE](LICENSE).
