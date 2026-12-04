# Installing nested bhyve, explained simply

🇬🇧 English · [🇮🇹 Italiano](install-it.md) · [🇫🇷 Français](install-fr.md) · [🇩🇪 Deutsch](install-de.md) · [🇪🇸 Español](install-es.md)

## What is this?

Imagine a box that can hold a smaller pretend computer. That box is **bhyve**, FreeBSD's virtual machine program. Normally the pretend computer inside the box cannot open its own box. This project changes that: the pretend computer gets its own box too. That is called **nested** virtualization:

- **Host**: your real computer, running FreeBSD 15.1.
- **Outer guest**: a FreeBSD virtual machine on the host.
- **Inner guest**: a virtual machine running inside the outer guest.

To do this you replace a piece of the FreeBSD kernel (the `vmm` module) with a new one called `vmm-restore`.

> **Test status:** We loaded this module in a FreeBSD 15.1 test VM running under Linux/KVM, and its first nested FreeBSD guest booted. This suggests the intended setup should work on a compatible bare-metal FreeBSD host, but that has not been verified. Trying to start one more guest (L3) crashed the first nested guest before firmware started. Do not treat L3 as working. See the [project status](../README.md#status).

## What you need

1. A computer with an **Intel** processor that supports VT-x with EPT. AMD does not work.
2. **FreeBSD 15.1-RELEASE** installed on it, 64-bit (amd64).
3. A user account, and the root password.
4. Internet access to download things.

## Step 1: Check your computer

Open a terminal and type:

```sh
freebsd-version -k
```

You should see something that starts with `15.1`. Now check the processor:

```sh
grep 'VT-x' /var/run/dmesg.boot
```

You should see a line that includes `EPT` and `UG`. If you don't, your computer can't run this. Stop here.

## Step 2: Get the FreeBSD source code

The new kernel piece has to be built against the exact FreeBSD you are running, so you need its source code in `/usr/src`. Become root:

```sh
su -
```

If `/usr/src/sys` already exists, skip to Step 3. Otherwise:

```sh
fetch https://download.freebsd.org/releases/amd64/15.1-RELEASE/src.txz
tar -C / -xf src.txz
```

## Step 3: Prepare the kernel "recipe folder"

Still as root:

```sh
cd /usr/src/sys/amd64/conf
config -d /tmp/kobj GENERIC
ls /tmp/kobj/opt_global.h
```

The last command should print the file name, which means it worked. If you run your own kernel instead of GENERIC, use its name instead of `GENERIC`.

Now go back to being yourself:

```sh
exit
```

## Step 4: Get this project

Put this project's folder (`nested-bhyve-freebsd`) somewhere in your home folder, for example by copying it or with `git clone`. Then go into it:

```sh
cd ~/nested-bhyve-freebsd
```

## Step 5: Build it

As your normal user (not root):

```sh
KERNBUILDDIR=/tmp/kobj sh build.sh
```

This takes a few minutes. At the end it says `Built into .../stage`. Nothing has been installed yet: everything sits in the `stage` folder.

## Step 6: Check what was built

```sh
sh tests/freebsd/check-stage.sh
```

Every line should start with `ok`. If one starts with `FAIL`, stop and read the message.

## Step 7: Install it

Become root and run the installer from the project folder:

```sh
su -
cd /home/YOURNAME/nested-bhyve-freebsd
sh install.sh
```

This copies the new kernel piece to `/boot/modules` and puts the new bhyve in `/usr/local/nested-vmm`. Your normal `/usr/sbin/bhyve` is not touched. It also creates a group called `vmm`.

Add yourself to that group (replace `YOURNAME`):

```sh
pw groupmod vmm -m YOURNAME
```

Log out and log back in so the group takes effect.

## Step 8: Turn it on

You can do this once by hand, or have it happen at every boot.

**Once, by hand.** Install polkit (it asks for the admin password safely):

```sh
pkg install polkit
```

If the old `vmm` is loaded, unload it as root. Do this only when no virtual machines are running:

```sh
kldunload vmm
```

Then, as yourself:

```sh
sh load.sh
```

Type the admin password when asked.

**At every boot instead.** As root:

```sh
sh install.sh --boot
```

Then reboot.

Check that it is loaded:

```sh
kldstat | grep vmm-restore
```

## Step 9: Start the outer guest

You need a disk image with FreeBSD on it (`disk.img`), and the UEFI firmware (`pkg install edk2-bhyve`). As yourself:

```sh
/usr/local/nested-vmm/bin/bhyve -M -S -o x86.nested_virt=true \
  -c 2 -m 2G -H -s 0,hostbridge \
  -s 2,virtio-blk,/path/to/disk.img \
  -s 31,lpc -l com1,stdio \
  -l bootrom,/usr/local/share/uefi-firmware/BHYVE_UEFI_CODE.fd \
  guestname
```

- `-o x86.nested_virt=true` is the magic switch that gives the guest its own box.
- `-M` means the VM disappears when you close bhyve. That is the only kind a normal user may create.
- `-S` keeps the outer guest's physical memory pages fixed. Nested virtualization requires wired memory.

## Step 10: Start the inner guest

Inside the outer guest, use FreeBSD's normal bhyve as usual: `kldload vmm`, then start a VM with `bhyve`. The outer guest uses stock FreeBSD; nothing from this project is installed inside it.

## How to undo everything

As root:

```sh
kldunload vmm-restore
rm /boot/modules/vmm-restore.ko
rm /usr/local/libexec/nested-vmm-load
rm /usr/local/share/polkit-1/actions/org.nestedbhyve.load.policy
rm -r /usr/local/nested-vmm
```

If you used `--boot`, delete these three lines from `/boot/loader.conf`:

```
vmm_load="YES"
vmm_name="vmm-restore"
hw.vmm.vmx.vept_keep=1
```

Then `kldload vmm` brings back the normal one.

## If something goes wrong

- **The build fails**: check that `/usr/src` matches your FreeBSD version (Step 2) and that `/tmp/kobj/opt_global.h` exists (Step 3).
- **`load.sh` says another vmm is loaded**: run `kldunload vmm` as root first.
- **The computer freezes or reboots**: this is the risk mentioned at the top. Boot normally, then undo the install as shown above.
- **It crashes while starting, after you used `--boot`**: at the FreeBSD boot menu choose "Escape to loader prompt" (key `3`), then type `unset vmm_load` and `boot`. The computer starts without the new module, and you can undo the install.
