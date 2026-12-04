# Verschachteltes bhyve, nur FreeBSD

[🇬🇧 English](README.md) · [🇮🇹 Italiano](README.it.md) · [🇫🇷 Français](README.fr.md) · 🇩🇪 Deutsch · [🇪🇸 Español](README.es.md)

Schritt-für-Schritt-Installationsanleitung in einfacher Sprache: [🇬🇧](docs/install-en.md) · [🇮🇹](docs/install-it.md) · [🇫🇷](docs/install-fr.md) · [🇩🇪](docs/install-de.md) · [🇪🇸](docs/install-es.md)

Der Host ist FreeBSD und führt bhyve aus. Der äußere Gast ist ein normales FreeBSD, das sein eigenes bhyve ausführt, also den inneren Gast. Der Hypervisor des Hosts ist `vmm-restore.ko`, gebaut aus diesem Baum. Das `/usr/sbin/bhyve` des Systems bleibt unverändert. Das bhyve aus diesem Baum wird nach `/usr/local/nested-vmm` installiert.

Die Quellen sind die Dateien für verschachteltes VMX sowie die Dateien aus `vmm`, `libvmmapi`, `bhyve` und `bhyvectl`, mit denen sie gebaut werden. Kernel-Header und `genassym.sh` kommen aus `/usr/src` des Hosts.

## Lizenz

Dateien dieses Projekts stehen unter BSD-2-Clause; siehe [`LICENSE`](LICENSE). Übernommene FreeBSD-Dateien behalten die Hinweise und Bedingungen aus `src/COPYRIGHT` und ihren Datei-Headern. Die von ACRN abgeleiteten VMX-Dateien behalten ihre BSD-3-Clause-Hinweise. `src/contrib/lib9p` behält ebenfalls die eigenen Lizenzhinweise, einschließlich der MIT-Bedingungen von libixp. Die Lizenz im Stammverzeichnis ersetzt diese dateibezogenen Lizenzen nicht.

> Maßgeblich ist die englische Fassung ([README.md](README.md)). Bei Abweichungen gilt sie.

## Stand

| Schritt | Stand |
|---|---|
| Shell-Syntax, polkit-Richtlinie, Regeln zu Rechten (`tests/lint.sh`) | Erfolgreich unter Linux. |
| Übersetzungsprüfung gegen FreeBSD-15.1-Header (`tests/syntax-15.1.sh`) | Erfolgreich unter Linux mit `gcc -fsyntax-only` gegen `releng/15.1`: alle Quellen des Moduls, libvmmapi, bhyve, bhyvectl und das Lade-Hilfsprogramm. Das ist kein echter Build: Nichts wird gelinkt, und FreeBSD baut mit clang. Kerneldateien nutzen die Optionen des Release-GENERIC und scheitern an unbenutzten Variablen, wie es ein Modulbau mit `-Werror` täte. |
| Build unter FreeBSD 15.1 (`build.sh`) | Nicht von Hand ausgeführt. Der CI-Job `freebsd-15-1` führt ihn in einer FreeBSD-15.1-VM aus. |
| Installation und Laden in einer FreeBSD-15.1-Test-VM | Erfolgreich geladen. Die Test-VM lief selbst unter Linux/KVM; ein Bare-Metal-FreeBSD-Host wurde damit nicht geprüft. |
| Erster verschachtelter FreeBSD-Gast | Gestartet und meldete VMX, EPT und Unrestricted Guest. |
| Weiter verschachtelter Gast (L3) | Im Test nicht funktionsfähig: Der Start ließ den Kernel des ersten verschachtelten FreeBSD-Gasts abstürzen, bevor die Firmware startete. |

**Erwartete Verwendung:** Ziel ist ein echter FreeBSD-Host mit einem äußeren FreeBSD-Gast, der wiederum eine eigene bhyve-VM startet. Der erste verschachtelte Gast startete im virtualisierten FreeBSD-Test; daher wird erwartet, dass diese vorgesehene Konfiguration auf einem kompatiblen Bare-Metal-FreeBSD-Host funktioniert. Dort wurde sie noch nicht geprüft. Der zusätzliche L3-Versuch gehört nicht zu diesem erwarteten Ergebnis und bleibt unbestätigt; im Test stürzte der Gastkernel ab. Erforderlich sind Intel VT-x, EPT und Unrestricted Guest.

## Herkunft und Umfang

Diese Arbeit begann mit dem von Marietto2008 veröffentlichten Code für verschachteltes bhyve. Das verlinkte Repository [bhyve-nested-strumenti](https://github.com/Marietto2008/bhyve-nested-strumenti) enthält vor allem Reproduktionswerkzeuge und Dokumentation. Dessen Herkunftsangaben nennen den begleitenden [`freebsd-src`-Zweig `vmm-nested-16`](https://github.com/Marietto2008/freebsd-src/tree/vmm-nested-16), Commit [`ec105b0`](https://github.com/Marietto2008/freebsd-src/commit/ec105b041f7283b7a015c48b3ec9495bf7ec6b83), als Referenz für Kernel und bhyve.

Diese Quelle zielte auf einen Entwicklungsstand von FreeBSD `main` mit `__FreeBSD_version` 1600028, bezeichnet als 16-CURRENT. Das war keine offizielle FreeBSD-16.0-Version. Das ursprüngliche Projekt behandelte außerdem Windows, Hyper-V, WSL2, Linux-Gäste und einen QEMU-Beschleuniger. Dieses Repository hat diese Ziele entfernt und den Code für FreeBSD 15.1-RELEASE angepasst, laut Stand vom 2026-12-03 die [neueste Produktionsversion](https://www.freebsd.org/releases/). Der Umfang ist ausschließlich FreeBSD und bhyve: ein FreeBSD-Host und verschachtelte FreeBSD-Gäste. QEMU sowie die Windows-, Linux- und WSL2-Pfade sind nicht enthalten.

### Änderungen, damit es gegen 15.1 baut

Der Baum war das `vmm`/bhyve von 15.1 mit Änderungen, von denen einige Schnittstellen nutzten, die es nur in neueren FreeBSD-Versionen gibt. Behoben wurde:

- `ppt.c` rief `pcie_flr_supported()` auf, das 15.1 nicht hat. Es prüft das PCIe-FLR-Fähigkeitsbit jetzt selbst.
- `vmx_nested.c` nutzte `UINT_MAX` ohne `<sys/limits.h>`, das ein 15.1-Kernel-Build nicht implizit einbindet.
- `vmm.c` und `vmx.c` riefen `lapic_ipi_alloc()` mit zwei Argumenten auf. 15.1 hat die Form mit einem Argument.
- `vtd.c`, `amdvi_hw.c` und `ivrs_drv.c` wiesen `PHYS_TO_DMAP()` ohne Cast an Zeiger zu. In 15.1 liefert es `vm_offset_t`.
- `share/mk/src.libnames.mk` behandelte `lib9p` als private Bibliothek (`-lprivate9p`). 15.1 installiert sie als `lib9p`.
- bhyve holt ACPICA und `x86/include/apicreg.h` jetzt aus dem `SYSDIR` des Hosts, nach den Headern dieses Baums. `build.sh` übergibt `SYSDIR`.
- bhyve und bhyvectl binden jetzt das `<vmmapi.h>` dieses Baums ein, nicht das des Hosts.
- `pci_virtio_scsi.c` nutzte `strtonumx()` und `__maybe_unused`. Es hat jetzt einen lokalen Parser mit Basis 0 und nutzt `__unused`.
- Das root-Hilfsprogramm rief `modfind()` ohne `<sys/module.h>` auf.
- `vmx.c` hatte `__diagused` an einer Variablen verloren, die nur `KASSERT` liest: ein Release-Bau (ohne `INVARIANTS`) mit `-Werror` scheitert.
- `pci_xhci.c` nutzte `XHCI_HCCPARAMS1`, das `xhcireg.h` in 15.1 nicht definiert. Der Baum verdeckte das mit neueren Kopien von `sys/dev/e1000`, `sys/dev/mii` und `sys/dev/usb`. Diese Kopien sind entfernt; bhyve liest diese Header aus dem `SYSDIR` des Hosts.

### Aus 15.1 übernommene Sicherheitskorrekturen

Der enthaltene Code ist älter als diese 15.1-Commits. Sie sind jetzt im Baum:

- `efbb1613` (FreeBSD-SA-26:84.vmm): ein Schreibzugriff des Gasts mit reservierten Bits auf `TSC_AUX` erreichte das MSR des Hosts. Derselbe Wert konnte auch über eine MSR-Ladeliste für VM-Entry oder VM-Exit von L1 kommen; siehe Sicherheit.
- `32b2ee469`: Behandlung des xHCI-Event-Rings (`pci_xhci.c` ist jetzt die Datei aus 15.1).
- `febb02e3`: Behandlung von Framebuffer-Größenänderungen (`pci_fbuf.c`, `rfb.c`, `bhyvegc.h` sind jetzt die Dateien aus 15.1).
- `016433c7`: Prüfung der HDA-Stream-Deskriptoren, zusammengeführt mit der Änderung dieses Baums, die vom Gast auslösbare Asserts in Fehler umwandelt.

### Ersatz für 15.1

15.1 fehlen einige Kernel-Schnittstellen, für die dieser `vmm`-Code geschrieben wurde. Das Modul nutzt stattdessen lokalen Ersatz:

- Die Gruppe `vmm` hat die gid 978, definiert im Modul. 15.1 hat kein `GID_VMM`.
- `PRIV_VMM_CREATE` und `PRIV_VMM_DESTROY` sind 711 und 712, definiert im Modul. In 15.1 gewährt `priv_check` unbekannte Rechte der uid 0 und verweigert sie allen anderen. Eine VM außerhalb des Monitor-Modus anzulegen erfordert daher root.
- Die Zahl der VMs pro Benutzer wird im Modul gezählt, nicht in `struct uidinfo`.
- Ablehnungen liefern eine einfache errno. Es gibt keine erweiterte Fehlerkategorie.

### Entfernt

- Der QEMU-Beschleunigermodus: `VM_SET_FLAGS`/`VM_GET_FLAGS`, `VM_RESET_INPLACE`, `VM_LAPIC_SET_STATE`/`GET_STATE`, `VM_LAPIC_CLEAR_IRR`, die `VM_OP_F_*`-Pfade im Kernel und die passenden libvmmapi-Aufrufe. bhyve hat sie nie benutzt. Zum Grund siehe Sicherheit.
- Windows- und Hyper-V-Debugging: die Hyper-V-SynIC-Erfassung (`hw.vmm.vmx.diag_vec`), das Abfangen von Vektor 30 in jeder VM und die Injektionsverfolgung `hw.vmm.vmx.debug_trace` / `dbg_*`, die bei jedem VM-Eintritt feste Adressen eines Gast-Kernels verglich.
- Die enthaltenen Quellen von e1000 (mit einem VF-Treiber für Hyper-V), mii und USB-Controllern. Keine davon wurde übersetzt.
- Die CPUID-Hypervisor-Signatur ist wieder `bhyve bhyve `, mit der Extended Destination ID in Bit 0, wie in 15.1. Sie war `KVMKVMKVM`.

Kommentare, die Windows oder Hyper-V nennen, beschreiben allgemeine VMX-Korrekturen, die mit diesem L1 gefunden wurden. Die Codepfade sind nicht Windows-spezifisch.

### Bekannte Probleme

- `vmx_nested.c` und `vmx_vept.c` enthalten noch viel Diagnosecode (Rekorder, Sonden, Verstärker für erzwungene Migration), verwoben mit dem Pfad der verschachtelten Exits. Er ist standardmäßig aus, und die sysctls, die Gastzustand ausgeben, erfordern Rechte. Ihn zu entfernen braucht Tests auf einem FreeBSD-Host.
- Die Namen einiger Diagnose-sysctls haben sich mit der Übersetzung der italienischen Bezeichner geändert (zum Beispiel heißt `vept_keep_rientro` jetzt `vept_keep_reentry`, `vept_vecchia_*` jetzt `vept_stale_*`). `hw.vmm.vmx.vept_keep`, das das Ladehilfsprogramm setzt, ist unverändert.

## Host

- FreeBSD 15.1-RELEASE auf amd64, Intel VT-x mit EPT und Unrestricted Guest. Das Modul wird gegen `/usr/src` dieses Kernels gebaut. Mit einer anderen Version kann der Build scheitern oder das Modul abgelehnt werden.
- `/usr/src` des laufenden Kernels und ein Kernel-obj-Verzeichnis mit `opt_global.h`: ein fertiger `buildkernel` oder eines, das mit `config -d DIR GENERIC` vorbereitet wurde (so macht es die CI).
- Ein C-Compiler. `edk2-bhyve`, falls der Gast per UEFI startet.
- Das Paket `polkit` und ein polkit-Agent, für `load.sh`.
- Eine Maschine, die abstürzen darf. Das Laden dieses Moduls ersetzt `vmm`.
- Die Gruppe `vmm` mit gid 978. `install.sh` legt sie an, wenn diese gid frei ist. Mitglieder dieser Gruppe können `/dev/vmmctl` öffnen.

## Bauen

`build.sh` baut nach `stage/` und kopiert nichts nach `/boot` oder `/usr`.

```sh
KERNBUILDDIR=/usr/obj/usr/src/amd64.amd64/sys/YOURKERNEL sh build.sh
```

`KERNBUILDDIR` ist das obj-Verzeichnis des laufenden Kernels. `SYSDIR` ist standardmäßig `/usr/src/sys`. `PREFIX` ist standardmäßig `/usr/local/nested-vmm`. bhyve wird mit dem rpath `$PREFIX/lib` gelinkt, und dieser Pfad wird in `stage/PREFIX` geschrieben. Ändern Sie `PREFIX` vor dem Bauen, nicht danach.

Nach dem Bauen können Sie das Ergebnis prüfen, ohne etwas zu laden:

```sh
sh tests/freebsd/check-stage.sh
```

Das Skript prüft, ob jedes Symbol, das das Modul braucht, vom laufenden Kernel exportiert wird, ob bhyve und bhyvectl ihre Bibliotheken finden und, als root, ob das Hilfsprogramm falsche Argumente ablehnt.

## Installieren

Als root:

```sh
sh install.sh
```

Das kopiert:

| aus `stage/` | nach |
|---|---|
| `vmm-restore.ko` | `/boot/kernel/vmm-restore.ko` |
| `libexec/nested-vmm-load` | `/usr/local/libexec/nested-vmm-load` |
| `share/polkit-1/actions/org.nestedbhyve.load.policy` | `/usr/local/share/polkit-1/actions/` |
| `bin/bhyve`, `bin/bhyvectl`, `lib/libvmmapi.so*` | das in `stage/PREFIX` gespeicherte Präfix |

`install.sh` nimmt keine Pfade an. `sh install.sh --boot` hängt außerdem diese Zeilen an `/boot/loader.conf` an und bricht ab, wenn einer der Schlüssel schon einen anderen Wert hat:

```
vmm_load="YES"
vmm_name="vmm-restore"
hw.vmm.vmx.vept_keep=1
```

Lassen Sie `install.sh` nicht über pkexec laufen. Das Skript liegt in diesem Baum, und das Konto, das gebaut hat, kann es ändern.

## Laden

Ein Administrator führt aus:

```sh
sh load.sh
```

Das entspricht `pkexec /usr/local/libexec/nested-vmm-load load`. polkit verlangt eine Administrator-Authentifizierung. Das Hilfsprogramm läuft als root und tut zwei Dinge: Es lädt `vmm-restore` und setzt `hw.vmm.vmx.vept_keep=1`. Es verweigert den Start, wenn schon ein anderes `vmm` geladen ist. Es nimmt weder Pfade noch andere sysctls an. `load.sh` ist nicht das Programm, das pkexec ausführt.

`hw.vmm.vmx.vept_keep=1` wird beim Anlegen einer verschachtelten VM gelesen. Mit `--boot` lädt der Loader das Modul beim Start, und der polkit-Schritt ist nur nötig, um ohne Neustart zu laden.

Wenn ein anderes `vmm` geladen ist und keine VM läuft, entladen Sie es vor `load.sh`:

```sh
kldunload vmm
```

Dieser Befehl braucht root. Das Hilfsprogramm entlädt keine Module für Sie.

## Einen verschachtelten Gast starten

Der Benutzer muss in der Gruppe `vmm` sein. `-M` ist der Monitor-Modus. Ein Benutzer ohne Sonderrechte kann nur so eine VM anlegen, und die VM wird zerstört, wenn bhyve endet. Nutzen Sie das bhyve aus diesem Baum, nicht `/usr/sbin/bhyve`.

```sh
/usr/local/nested-vmm/bin/bhyve -M -S -o x86.nested_virt=true \
  -c 2 -m 2G -H -s 0,hostbridge \
  -s 2,virtio-blk,/path/to/disk.img \
  -s 31,lpc -l com1,stdio \
  -l bootrom,/usr/local/share/uefi-firmware/BHYVE_UEFI_CODE.fd \
  guestname
```

`-S` hält den Speicher des äußeren Gasts fest, damit seine physischen Seiten stabil bleiben. Verschachtelte Virtualisierung benötigt fest verdrahteten Gastspeicher.

Das Disk-Image und die Firmware müssen für diesen Benutzer lesbar sein. Der Firmware-Pfad ist die übliche Datei aus `edk2-bhyve`. Eine Jail mit `allow.vmm` kann normale VMs ausführen. Verschachteltes VMX braucht zusätzlich `allow.vmm_nested`.

## Was weiterhin root ist

`install.sh` ist root, weil es nach `/boot/kernel` und `/usr/local` schreibt. `load.sh` ist ein Administrator, der sich über polkit authentifiziert. Der Prozess des Hilfsprogramms ist root. Den Gast startet ein Benutzer der Gruppe `vmm`.

## Sicherheit

- `/dev/vmmctl` ist 0660 root:vmm. Der Knoten einer VM ist 0600 und gehört dem, der sie angelegt hat. `/dev/pptN` (BAR-Zugriff aus dem Userland) ist 0600 root.
- Der QEMU-Modus erlaubte jedem Benutzer, der einen VM-Knoten öffnen kann, eine laufende VM mit `VM_SET_FLAGS` in den QEMU-Modus zu schalten. Dieses ioctl nahm keine Sperren und gab die Kernel-Timer (vatpit, vhpet, vrtc, vpmtmr) frei, während vCPUs und andere ioctls sie noch benutzen konnten; wurde das Flag wieder gelöscht, rief der Abbau der VM `vrtc_cleanup(NULL)` auf. Beides sind Abstürze des Host-Kernels durch einen Benutzer der Gruppe `vmm`. Der Modus ist entfernt.
- Die MSR-Ladelisten für VM-Entry und VM-Exit von L1 werden geprüft, bevor ein Wert ein MSR des Hosts erreicht. Adresse, Größe und Bereichsberechnung der Liste werden validiert, ebenso kanonische Adressen für `LSTAR`, `CSTAR` und `KGSBASE`, reservierte Bits für `TSC_AUX` und `SF_MASK` sowie gültige Speichertypen für `PAT`. Ungültige Eingaben lassen den VM-Entry wie auf echter Hardware scheitern.
- Die Diagnose-sysctls, die Gastzustand ausgeben (`hw.vmm.vmx.nested_hcall_*`, `nested_diag_pfrec_dump`, `nested_diag_viol01`, `nested_diag_e0*`, `nested_diag_q48`), erfordern zum Lesen Rechte. Der Hypercall-Rekorder (`hw.vmm.vmx.nested_hcall_reg`) ist standardmäßig aus. Vor dieser Änderung war er an und für jeden lokalen Benutzer lesbar.
- Einige Diagnosen schreiben, wenn sie eingeschaltet sind, Gastadressen in den Kernel-Nachrichtenpuffer. Mit `security.bsd.unprivileged_read_msgbuf=1` können andere Benutzer sie lesen.
- Wer baut, bestimmt, was `install.sh` nach `/boot/kernel` kopiert. Bauen erfordert daher dasselbe Vertrauen wie Installieren. `install.sh` folgt beim Ändern von Rechten keinen symbolischen Links.
- `vmx_vept.c` (Shadow-EPT) ist der riskanteste Code: Ein Fehler dort beschädigt den Speicher des verschachtelten Gasts. Er wurde nie mit Fuzzing getestet.

## Tests und CI

| Skript | Wo | Was |
|---|---|---|
| `tests/lint.sh` | überall | Shell-Syntax, shellcheck, polkit-Richtlinie, Regeln für Hilfsprogramm und pkexec, 15.1-Ersatz, die Sicherheitskorrekturen oben, Rechteprüfung bei sysctls mit Gastzustand, kein QEMU-Modus und keine enthaltenen Treiber, kein Italienisch in Kommentaren, Zeichenketten oder Bezeichnern |
| `tests/syntax-15.1.sh` | Linux oder FreeBSD | `gcc -fsyntax-only` jeder Quelle gegen einen Checkout von `releng/15.1` (`FREEBSD_SRC=...`, sonst klont es einen) |
| `tests/freebsd/check-stage.sh` | FreeBSD 15.1, nach `build.sh` | Modulsymbole sind im laufenden Kernel auflösbar, Bibliotheken werden gefunden, Argumentprüfung des Hilfsprogramms |

GitHub Actions in `.github/workflows/`:

- `build.yml`: Lint, die 15.1-Syntaxprüfung sowie `build.sh` + `check-stage.sh` in einer FreeBSD-15.1-VM (`vmactions/freebsd-vm`). Der VM-Job lädt das Modul nicht.
- `security.yml`: `tests/lint.sh`, semgrep und flawfinder (SARIF-Berichte stehen als Workflow-Artefakte zum Herunterladen bereit), cppcheck (blockierend für das Hilfsprogramm, nur Bericht für die Kerneldateien) und eine Geheimnissuche mit gitleaks. Er läuft auch wöchentlich.
