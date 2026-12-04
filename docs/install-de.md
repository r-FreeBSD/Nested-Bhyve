# Verschachteltes bhyve installieren, einfach erklärt

[🇬🇧 English](install-en.md) · [🇮🇹 Italiano](install-it.md) · [🇫🇷 Français](install-fr.md) · 🇩🇪 Deutsch · [🇪🇸 Español](install-es.md)

## Was ist das?

Stell dir eine Kiste vor, in die ein kleinerer Spielzeug-Computer passt. Diese Kiste ist **bhyve**, das Programm von FreeBSD für virtuelle Maschinen. Normalerweise kann der Spielzeug-Computer in der Kiste keine eigene Kiste aufmachen. Dieses Projekt ändert das: Auch der Spielzeug-Computer bekommt seine eigene Kiste. Das nennt man **verschachtelte** Virtualisierung:

- **Host**: dein echter Computer mit FreeBSD 15.1.
- **Äußerer Gast**: eine virtuelle FreeBSD-Maschine auf dem Host.
- **Innerer Gast**: eine virtuelle Maschine, die im äußeren Gast läuft.

Dafür wird ein Teil des FreeBSD-Kernels (das Modul `vmm`) durch ein neues namens `vmm-restore` ersetzt.

> **Teststatus:** Wir haben dieses Modul in einer FreeBSD-15.1-Test-VM unter Linux/KVM geladen; der erste verschachtelte FreeBSD-Gast startete. Das spricht dafür, dass die vorgesehene Konfiguration auf einem kompatiblen Bare-Metal-FreeBSD-Host funktionieren sollte, wurde dort aber noch nicht geprüft. Der Versuch, einen weiteren Gast (L3) zu starten, ließ den ersten verschachtelten Gast vor dem Firmwarestart abstürzen. L3 gilt daher nicht als funktionsfähig. Siehe den [Projektstatus](../README.md#status).

## Was du brauchst

1. Einen Computer mit **Intel**-Prozessor, der VT-x mit EPT kann. AMD funktioniert nicht.
2. **FreeBSD 15.1-RELEASE**, 64 Bit (amd64), installiert.
3. Ein Benutzerkonto und das root-Passwort.
4. Internetzugang zum Herunterladen.

## Schritt 1: Den Computer prüfen

Öffne ein Terminal und tippe:

```sh
freebsd-version -k
```

Du solltest etwas sehen, das mit `15.1` anfängt. Prüfe jetzt den Prozessor:

```sh
grep 'VT-x' /var/run/dmesg.boot
```

Du solltest eine Zeile sehen, in der `EPT` und `UG` stehen. Wenn nicht, kann dein Computer das nicht. Hör hier auf.

## Schritt 2: Den FreeBSD-Quellcode holen

Das neue Kernel-Teil muss für genau das FreeBSD gebaut werden, das du benutzt. Dafür brauchst du dessen Quellcode in `/usr/src`. Werde root:

```sh
su -
```

Wenn es `/usr/src/sys` schon gibt, geh zu Schritt 3. Sonst:

```sh
fetch https://download.freebsd.org/releases/amd64/15.1-RELEASE/src.txz
tar -C / -xf src.txz
```

## Schritt 3: Den „Rezeptordner" des Kernels vorbereiten

Immer noch als root:

```sh
cd /usr/src/sys/amd64/conf
config -d /tmp/kobj GENERIC
ls /tmp/kobj/opt_global.h
```

Der letzte Befehl sollte den Dateinamen ausgeben. Dann hat es geklappt. Wenn du statt GENERIC einen eigenen Kernel benutzt, schreib dessen Namen statt `GENERIC`.

Werde jetzt wieder du selbst:

```sh
exit
```

## Schritt 4: Dieses Projekt holen

Leg den Projektordner (`nested-bhyve-freebsd`) irgendwo in deinen Home-Ordner, zum Beispiel durch Kopieren oder mit `git clone`. Dann geh hinein:

```sh
cd ~/nested-bhyve-freebsd
```

## Schritt 5: Bauen

Als normaler Benutzer (nicht root):

```sh
KERNBUILDDIR=/tmp/kobj sh build.sh
```

Das dauert ein paar Minuten. Am Ende steht `Built into .../stage`. Installiert ist noch nichts: Alles liegt im Ordner `stage`.

## Schritt 6: Prüfen, was gebaut wurde

```sh
sh tests/freebsd/check-stage.sh
```

Jede Zeile sollte mit `ok` anfangen. Fängt eine mit `FAIL` an, hör auf und lies die Meldung.

## Schritt 7: Installieren

Werde root und starte das Installationsskript im Projektordner:

```sh
su -
cd /home/DEINNAME/nested-bhyve-freebsd
sh install.sh
```

Es kopiert das neue Kernel-Teil nach `/boot/modules` und legt das neue bhyve nach `/usr/local/nested-vmm`. Dein normales `/usr/sbin/bhyve` bleibt unverändert. Außerdem legt es eine Gruppe namens `vmm` an.

Füge dich dieser Gruppe hinzu (ersetze `DEINNAME`):

```sh
pw groupmod vmm -m DEINNAME
```

Melde dich ab und wieder an, damit die Gruppe gilt.

## Schritt 8: Einschalten

Du kannst es einmal von Hand machen oder bei jedem Start automatisch.

**Einmal, von Hand.** Installiere polkit (es fragt sicher nach dem Admin-Passwort):

```sh
pkg install polkit
```

Wenn das alte `vmm` geladen ist, entlade es als root. Mach das nur, wenn keine virtuellen Maschinen laufen:

```sh
kldunload vmm
```

Dann als du selbst:

```sh
sh load.sh
```

Gib das Admin-Passwort ein, wenn danach gefragt wird.

**Stattdessen bei jedem Start.** Als root:

```sh
sh install.sh --boot
```

Dann neu starten.

Prüfe, ob es geladen ist:

```sh
kldstat | grep vmm-restore
```

## Schritt 9: Den äußeren Gast starten

Du brauchst ein Disk-Image mit FreeBSD (`disk.img`) und die UEFI-Firmware (`pkg install edk2-bhyve`). Als du selbst:

```sh
/usr/local/nested-vmm/bin/bhyve -M -S -o x86.nested_virt=true \
  -c 2 -m 2G -H -s 0,hostbridge \
  -s 2,virtio-blk,/path/to/disk.img \
  -s 31,lpc -l com1,stdio \
  -l bootrom,/usr/local/share/uefi-firmware/BHYVE_UEFI_CODE.fd \
  guestname
```

- `-o x86.nested_virt=true` ist der Zauberschalter, der dem Gast seine eigene Kiste gibt.
- `-M` heißt, dass die VM verschwindet, wenn du bhyve schließt. Nur diese Art darf ein normaler Benutzer anlegen.
- `-S` hält die physischen Speicherseiten des äußeren Gasts fest. Verschachtelte Virtualisierung benötigt fest verdrahteten Speicher.

## Schritt 10: Den inneren Gast starten

Im äußeren Gast benutzt du das normale bhyve von FreeBSD wie immer: `kldload vmm`, dann startest du eine VM mit `bhyve`. Der äußere Gast nutzt ein normales FreeBSD: Darin wird nichts aus diesem Projekt installiert.

## Alles rückgängig machen

Als root:

```sh
kldunload vmm-restore
rm /boot/modules/vmm-restore.ko
rm /usr/local/libexec/nested-vmm-load
rm /usr/local/share/polkit-1/actions/org.nestedbhyve.load.policy
rm -r /usr/local/nested-vmm
```

Wenn du `--boot` benutzt hast, lösche diese drei Zeilen aus `/boot/loader.conf`:

```
vmm_load="YES"
vmm_name="vmm-restore"
hw.vmm.vmx.vept_keep=1
```

Danach bringt `kldload vmm` das normale Modul zurück.

## Wenn etwas schiefgeht

- **Das Bauen scheitert**: Prüfe, ob `/usr/src` zu deiner FreeBSD-Version passt (Schritt 2) und ob `/tmp/kobj/opt_global.h` existiert (Schritt 3).
- **`load.sh` meldet, dass ein anderes vmm geladen ist**: Führe zuerst als root `kldunload vmm` aus.
- **Der Computer friert ein oder startet neu**: Das ist das Risiko, vor dem oben gewarnt wird. Starte normal und mach die Installation wie oben rückgängig.
- **Er stürzt beim Starten ab, nachdem du `--boot` benutzt hast**: Wähle im FreeBSD-Startmenü „Escape to loader prompt" (Taste `3`), tippe `unset vmm_load` und dann `boot`. Der Computer startet ohne das neue Modul, und du kannst die Installation rückgängig machen.
