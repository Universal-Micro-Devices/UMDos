# Design notes

Working notes for each development phase of UMDos, in chronological order.
They are written in Chinese; the code and commit messages are in English.

| Doc | Phase | Subject |
|---|---|---|
| [p3-p4.md](p3-p4.md) | P3 – P4 | console output, keyboard input, shell skeleton |
| [p5-p6.md](p5-p6.md) | P5 – P6 | interrupts, timer, IDT/IRQ |
| [p7-p8.md](p7-p8.md) | P7 – P8 | memory management, paging, heap |
| [p9-p10.md](p9-p10.md) | P9 – P10 | VFS, filesystem, persistence |
| [p11-p12.md](p11-p12.md) | P11 – P12 | tasks, scheduling, syscalls |
| [p13-p14.md](p13-p14.md) | P13 – P14 | SMP, per-CPU data, spinlocks |
| [p15-p16.md](p15-p16.md) | P15 – P16 | ATA PIO, AHCI, PCI |
| [p17.md](p17.md) | P17 | graphics mode, fonts, desktop UI |
| [p18.md](p18.md) | P18 | AHCI port reset / retry, multi-disk self-test |
| [p20.md](p20.md) | P20 | `.umpkg` minimal application packages, `/apps` platform |
| [p21.md](p21.md) | P21 | AC'97 audio driver, `audio_write` syscall |

Supporting work that landed with the v2.6.112 release:

| Doc | Content |
|---|---|
| [usb-uhci.md](usb-uhci.md) | UHCI USB 1.1 host controller, HID boot keyboard/mouse |
| [uefi-ovmf.md](uefi-ovmf.md) | UEFI path verified under OVMF + QEMU |
| [ahci-qemu-verify.md](ahci-qemu-verify.md) | AHCI read/write verified on a real QEMU AHCI controller |
| [real-hw-fixes.md](real-hw-fixes.md) | boot fixes found by running on emulated real hardware |
| [p20-regression.md](p20-regression.md) | P20 regression record |

Release and acceptance records:

| Doc | Content |
|---|---|
| [release-split.md](release-split.md) | how the `base` / `public` release snapshots are derived |
| [roadmap-status.md](roadmap-status.md) | phase-by-phase status against the roadmap |
| [verification.md](verification.md) | verification runs and evidence |
| [test-matrix.md](test-matrix.md) | test matrix: what is covered, on which platform |

Reference material:

| Doc | Content |
|---|---|
| [boot-map.md](boot-map.md) | sector layout of the boot chain and kernel |
| [roadmap.md](roadmap.md) | phase roadmap and open items |
| [audit.md](audit.md) | code audit findings |
| [classic-ui.md](classic-ui.md) | classic DOS-style UI specification |
| [branding.md](branding.md) | name, logo, palette |
| [screens.md](screens.md) | screen inventory |
| [ui-refresh.md](ui-refresh.md) | UI refresh pass |
| [third-party-assets.md](third-party-assets.md) | asset provenance and licenses |
