# Nested bhyve, FreeBSD only

🇬🇧 English · [🇮🇹 Italiano](README.it.md) · [🇫🇷 Français](README.fr.md) · [🇩🇪 Deutsch](README.de.md) · [🇪🇸 Español](README.es.md)

Step-by-step install guide in plain language: [🇬🇧](docs/install-en.md) · [🇮🇹](docs/install-it.md) · [🇫🇷](docs/install-fr.md) · [🇩🇪](docs/install-de.md) · [🇪🇸](docs/install-es.md)

The host is FreeBSD. It runs bhyve. The outer guest is stock FreeBSD and runs its own bhyve, which is the inner guest. The host hypervisor is `vmm-restore.ko` built from this tree. Stock `/usr/sbin/bhyve` is left in place. This tree's bhyve is installed under `/usr/local/nested-vmm`.

The sources are the nested VMX files plus the `vmm`, `libvmmapi`, `bhyve`, and `bhyvectl` files they compile with. Kernel headers and `genassym.sh` come from the host's `/usr/src`.

## License

Project-authored files are licensed under BSD-2-Clause; see [`LICENSE`](LICENSE). Imported FreeBSD files retain the notices and terms in `src/COPYRIGHT` and their file headers. The nested VMX files derived from ACRN retain their BSD-3-Clause notices. `src/contrib/lib9p` also retains its component-specific notices, including libixp's MIT terms. The root license does not replace those file-level licenses.

## Status

| Step | State |
|---|---|
| Shell syntax, polkit policy, privilege-boundary rules (`tests/lint.sh`) | Passes on Linux. |
| Compile check against FreeBSD 15.1 headers (`tests/syntax-15.1.sh`) | Passes on Linux with `gcc -fsyntax-only` against `releng/15.1`: every module source, libvmmapi, bhyve, bhyvectl and the load helper. Kernel files use release GENERIC options and fail on unused variables, as a `-Werror` module build would. This is not a build: nothing is linked, and FreeBSD builds with clang. |
| Build on FreeBSD 15.1 (`build.sh`) | Not run by hand. The CI job `freebsd-15-1` runs it in a FreeBSD 15.1 VM. |
| Install and load in a FreeBSD 15.1 test VM | Loaded successfully. The test VM itself was running under Linux/KVM, so this does not verify a bare-metal FreeBSD host. |
| First nested FreeBSD guest | Booted and reported VMX, EPT, and unrestricted-guest support. |
| Further nested guest (L3) | Not working in the test: starting it crashed the first nested FreeBSD guest in the kernel before firmware started. |

**Expected use:** The target setup is a real FreeBSD host running an outer FreeBSD guest, which then runs its own bhyve guest. The first nested guest booted in our virtualized FreeBSD test, so this intended setup is expected to work on a compatible bare-metal FreeBSD host, but it has not yet been verified there. The extra L3 attempt is not part of that expected result and remains unsupported/unverified; it crashed the guest kernel in our test. A FreeBSD host with Intel VT-x, EPT, and unrestricted guest support is required.

## Source and scope

This work started from the nested bhyve code published by Marietto2008. The linked [bhyve-nested-strumenti repository](https://github.com/Marietto2008/bhyve-nested-strumenti) is primarily its reproduction tools and documentation; its provenance notes identify the companion [`freebsd-src` `vmm-nested-16` branch](https://github.com/Marietto2008/freebsd-src/tree/vmm-nested-16), at commit [`ec105b0`](https://github.com/Marietto2008/freebsd-src/commit/ec105b041f7283b7a015c48b3ec9495bf7ec6b83), as the kernel/bhyve source reference.

That source targeted a FreeBSD `main` development snapshot with `__FreeBSD_version` 1600028, described as 16-CURRENT. It was not an official FreeBSD 16.0 release. The original project also covered Windows, Hyper-V, WSL2, Linux guests, and a QEMU accelerator. This repository has removed those targets and adapted the code to FreeBSD 15.1-RELEASE, which was the [latest production release](https://www.freebsd.org/releases/) as of 2026-12-03. Its scope is FreeBSD and bhyve only: a FreeBSD host and FreeBSD nested guests. It does not include the QEMU accelerator or the Windows, Linux, or WSL2 paths.

### Changes made so it compiles against 15.1

The tree was 15.1's `vmm`/bhyve plus changes, some of which used interfaces only in newer FreeBSD. These were fixed:

- `ppt.c` called `pcie_flr_supported()`, which 15.1 lacks. It now checks the PCIe FLR capability bit itself.
- `vmx_nested.c` used `UINT_MAX` without `<sys/limits.h>`, which a 15.1 kernel build does not include implicitly.
- `vmm.c` and `vmx.c` called the two-argument `lapic_ipi_alloc()`. 15.1 has the one-argument form.
- `vtd.c`, `amdvi_hw.c` and `ivrs_drv.c` assigned `PHYS_TO_DMAP()` to pointers without a cast. On 15.1 it returns `vm_offset_t`.
- `share/mk/src.libnames.mk` treated `lib9p` as a private library (`-lprivate9p`). 15.1 installs it as `lib9p`.
- bhyve now gets ACPICA and `x86/include/apicreg.h` from the host's `SYSDIR`, after this tree's headers. `build.sh` passes `SYSDIR`.
- bhyve and bhyvectl now include this tree's `<vmmapi.h>`, not the host's.
- `pci_virtio_scsi.c` used `strtonumx()` and `__maybe_unused`. It now has a local base-0 parser and uses `__unused`.
- The root helper called `modfind()` without `<sys/module.h>`.
- `vmx.c` dropped `__diagused` from a variable only read by `KASSERT`, which fails a release (non-`INVARIANTS`) build under `-Werror`.
- `pci_xhci.c` used `XHCI_HCCPARAMS1`, which 15.1's `xhcireg.h` does not define. The tree had hidden this by vendoring newer copies of `sys/dev/e1000`, `sys/dev/mii` and `sys/dev/usb`. Those copies are gone; bhyve now reads those headers from the host's `SYSDIR`.

### Security fixes merged from 15.1

The vendored code predates these 15.1 commits. They are now in the tree:

- `efbb1613` (FreeBSD-SA-26:84.vmm): a guest write of reserved bits to `TSC_AUX` reached the host MSR. The same value could also arrive through an L1 VM-entry or VM-exit MSR-load list; see Security.
- `32b2ee469`: xHCI event ring handling (`pci_xhci.c` is now 15.1's).
- `febb02e3`: framebuffer resize handling (`pci_fbuf.c`, `rfb.c`, `bhyvegc.h` are now 15.1's).
- `016433c7`: HDA stream descriptor validation, merged with this tree's change that turns guest-triggerable asserts into errors.

### 15.1 substitutes

15.1 does not have some of the kernel interfaces this `vmm` code was written against. The module uses local substitutes instead:

- Group `vmm` is gid 978, defined in the module. 15.1 has no `GID_VMM`.
- `PRIV_VMM_CREATE` and `PRIV_VMM_DESTROY` are 711 and 712, defined in the module. 15.1's `priv_check` grants unknown privileges to uid 0 and denies them to everyone else, so creating a VM that is not in monitor mode requires root.
- The per-user VM count is kept inside the module, not in `struct uidinfo`.
- Denials return a plain errno. There is no extended error category.

### Removed

- The QEMU accelerator mode: `VM_SET_FLAGS`/`VM_GET_FLAGS`, `VM_RESET_INPLACE`, `VM_LAPIC_SET_STATE`/`GET_STATE`, `VM_LAPIC_CLEAR_IRR`, the `VM_OP_F_*` paths in the kernel, and the matching libvmmapi calls. bhyve never used them. See Security for why this mattered.
- Windows and Hyper-V debugging: the Hyper-V SynIC capture (`hw.vmm.vmx.diag_vec`), the vector 30 intercept on every VM, and the `hw.vmm.vmx.debug_trace` / `dbg_*` injection tracing, which included checks against fixed guest kernel addresses on every VM entry.
- The vendored e1000 (including a Hyper-V VF driver), mii and USB controller sources. None were compiled.
- The CPUID hypervisor signature is `bhyve bhyve ` again, with the extended destination ID in bit 0, as in 15.1. It was `KVMKVMKVM`.

Comments that name Windows or Hyper-V describe generic VMX fixes that were found with that L1. The code paths are not Windows-specific.

### Known issues

- `vmx_nested.c` and `vmx_vept.c` still carry a lot of diagnostic code (recorders, probes, forced-migration amplifiers), threaded through the nested exit path. It is off by default and the sysctls that dump guest state require privilege. Removing it needs testing on a FreeBSD host.
- Diagnostic sysctl names changed when Italian identifiers were translated (for example `vept_keep_rientro` is now `vept_keep_reentry`, `vept_vecchia_*` is now `vept_stale_*`). `hw.vmm.vmx.vept_keep`, which the load helper sets, did not change.

## Host

- FreeBSD 15.1-RELEASE on amd64, Intel VT-x with EPT and unrestricted guest. The module is compiled against that kernel's `/usr/src`. A different release can fail to compile or refuse to load the module.
- `/usr/src` for the running kernel, and a kernel objdir that has `opt_global.h`: a finished `buildkernel`, or one prepared with `config -d DIR GENERIC` (what CI does).
- A C compiler. `edk2-bhyve` if the guest boots UEFI.
- The `polkit` package and a polkit agent, for `load.sh`.
- A machine you can crash. Loading this module replaces `vmm`.
- Group `vmm` with gid 978. `install.sh` creates it when that gid is free. Members of that group can open `/dev/vmmctl`.

## Build

`build.sh` compiles into `stage/` and does not copy anything into `/boot` or `/usr`.

```sh
KERNBUILDDIR=/usr/obj/usr/src/amd64.amd64/sys/YOURKERNEL sh build.sh
```

`KERNBUILDDIR` is the objdir of the running kernel. `SYSDIR` defaults to `/usr/src/sys`. `PREFIX` defaults to `/usr/local/nested-vmm`. bhyve is linked with an rpath of `$PREFIX/lib`, and that path is written to `stage/PREFIX`. Change `PREFIX` before building, not after.

After a build, check the result without loading anything:

```sh
sh tests/freebsd/check-stage.sh
```

It checks that every symbol the module needs is exported by the running kernel, that bhyve and bhyvectl find their libraries, and, as root, that the helper refuses bad arguments.

## Install

As root:

```sh
sh install.sh
```

This copies:

| from `stage/` | to |
|---|---|
| `vmm-restore.ko` | `/boot/kernel/vmm-restore.ko` |
| `libexec/nested-vmm-load` | `/usr/local/libexec/nested-vmm-load` |
| `share/polkit-1/actions/org.nestedbhyve.load.policy` | `/usr/local/share/polkit-1/actions/` |
| `bin/bhyve`, `bin/bhyvectl`, `lib/libvmmapi.so*` | the prefix recorded in `stage/PREFIX` |

`install.sh` takes no paths. `sh install.sh --boot` also appends these lines to `/boot/loader.conf`, and stops if one of the keys is already set to a different value:

```
vmm_load="YES"
vmm_name="vmm-restore"
hw.vmm.vmx.vept_keep=1
```

Do not point pkexec at `install.sh`. The script lives in this tree, which the account that built it can write.

## Load

An administrator runs:

```sh
sh load.sh
```

That is `pkexec /usr/local/libexec/nested-vmm-load load`. polkit asks for administrator authentication. The helper runs as root and does two things: it loads `vmm-restore`, and it sets `hw.vmm.vmx.vept_keep=1`. It refuses to run when a different `vmm` is already loaded. It accepts no path and no other sysctl. `load.sh` is not the program pkexec runs.

`hw.vmm.vmx.vept_keep=1` is read when a nested VM is created. With `--boot`, the loader loads the module at boot and the polkit step is only needed for a load without a reboot.

If another `vmm` is loaded and no VM is running, unload it before `load.sh`:

```sh
kldunload vmm
```

That command is root. The helper will not unload a module for you.

## Run a nested guest

The user must be in group `vmm`. `-M` is monitor mode. An unprivileged user can create a VM only that way, and the VM is destroyed when bhyve exits. Use this tree's bhyve, not `/usr/sbin/bhyve`.

```sh
/usr/local/nested-vmm/bin/bhyve -M -S -o x86.nested_virt=true \
  -c 2 -m 2G -H -s 0,hostbridge \
  -s 2,virtio-blk,/path/to/disk.img \
  -s 31,lpc -l com1,stdio \
  -l bootrom,/usr/local/share/uefi-firmware/BHYVE_UEFI_CODE.fd \
  guestname
```

`-S` wires the outer guest's memory so its physical pages stay fixed. Nested virtualization requires wired guest memory.

The disk image and firmware must be readable by that user. The firmware path is the usual `edk2-bhyve` file. A jail with `allow.vmm` can run ordinary VMs. Nested VMX also needs `allow.vmm_nested`.

## What root still is

`install.sh` is root because it writes `/boot/kernel` and `/usr/local`. `load.sh` is an administrator authenticating through polkit. The helper process is root. Starting the guest is a user in group `vmm`.

## Security

- `/dev/vmmctl` is 0660 root:vmm. A VM node is 0600 and owned by its creator. `/dev/pptN` (userland BAR access) is 0600 root.
- The QEMU mode let any user who can open a VM node switch a running VM into QEMU mode with `VM_SET_FLAGS`. That ioctl took no locks and freed the in-kernel timers (vatpit, vhpet, vrtc, vpmtmr) while vCPUs and other ioctls could still use them, and clearing the flag again made VM teardown call `vrtc_cleanup(NULL)`. Both are host kernel crashes from a `vmm` group user. The mode is removed.
- L1's VM-entry and VM-exit MSR-load lists are checked before a value can reach a host MSR. The list address, size, and address-range arithmetic are validated, along with canonical addresses for `LSTAR`, `CSTAR` and `KGSBASE`, reserved bits for `TSC_AUX` and `SF_MASK`, and valid memory types for `PAT`. Invalid input fails VM entry, as on hardware.
- The diagnostic sysctls that dump guest state (`hw.vmm.vmx.nested_hcall_*`, `nested_diag_pfrec_dump`, `nested_diag_viol01`, `nested_diag_e0*`, `nested_diag_q48`) require privilege to read. The hypercall recorder (`hw.vmm.vmx.nested_hcall_reg`) is off by default. Before this change it was on and readable by any local user.
- Some diagnostics print guest addresses to the kernel message buffer when they are turned on. If you set `security.bsd.unprivileged_read_msgbuf=1`, other users can read them.
- The build user controls what `install.sh` copies into `/boot/kernel`, so building is as trusted as installing. `install.sh` does not follow symlinks when it changes modes.
- `vmx_vept.c` (shadow EPT) is the highest-risk code: a bug there corrupts nested guest memory. It has had no fuzzing.

## Tests and CI

| Script | Where | What |
|---|---|---|
| `tests/lint.sh` | anywhere | shell syntax, shellcheck, polkit policy, helper and pkexec rules, 15.1 substitutes, the security fixes above, privilege checks on guest-state sysctls, no QEMU mode or vendored drivers, no Italian in comments, strings or identifiers |
| `tests/syntax-15.1.sh` | Linux or FreeBSD | `gcc -fsyntax-only` of every source against a `releng/15.1` checkout (`FREEBSD_SRC=...`, or it clones one) |
| `tests/freebsd/check-stage.sh` | FreeBSD 15.1, after `build.sh` | module symbols resolve in the running kernel, libraries resolve, helper argument handling |

GitHub Actions in `.github/workflows/`:

- `build.yml`: lint, the 15.1 syntax check, and `build.sh` + `check-stage.sh` in a FreeBSD 15.1 VM (`vmactions/freebsd-vm`). The VM job does not load the module.
- `security.yml`: `tests/lint.sh`, semgrep and flawfinder (SARIF reports are downloadable workflow artifacts), cppcheck (fails on the helper, report-only on the kernel files), and a gitleaks secret scan. It also runs weekly.
