# Instalar bhyve anidado, explicado de forma sencilla

[🇬🇧 English](install-en.md) · [🇮🇹 Italiano](install-it.md) · [🇫🇷 Français](install-fr.md) · [🇩🇪 Deutsch](install-de.md) · 🇪🇸 Español

## ¿Qué es esto?

Imagina una caja en la que cabe un ordenador de juguete más pequeño. Esa caja es **bhyve**, el programa de máquinas virtuales de FreeBSD. Normalmente, el ordenador de juguete que está dentro de la caja no puede abrir su propia caja. Este proyecto lo cambia: el ordenador de juguete también tiene su caja. A eso se le llama virtualización **anidada**:

- **Anfitrión**: tu ordenador de verdad, con FreeBSD 15.1.
- **Invitado externo**: una máquina virtual FreeBSD en el anfitrión.
- **Invitado interno**: una máquina virtual que se ejecuta dentro del invitado externo.

Para conseguirlo se sustituye una pieza del núcleo de FreeBSD (el módulo `vmm`) por una nueva llamada `vmm-restore`.

> **Estado de las pruebas:** Cargamos este módulo en una VM de prueba FreeBSD 15.1 que se ejecutaba sobre Linux/KVM, y arrancó su primer invitado FreeBSD anidado. Esto indica que la configuración prevista debería funcionar en un anfitrión FreeBSD compatible sobre hardware real, pero aún no se ha verificado. Al intentar iniciar otro invitado (L3), se bloqueó el primer invitado anidado antes de iniciar el firmware. No se debe considerar que L3 funciona. Consulta el [estado del proyecto](../README.md#status).

## Qué necesitas

1. Un ordenador con procesador **Intel** que admita VT-x con EPT. AMD no funciona.
2. **FreeBSD 15.1-RELEASE** instalado, de 64 bits (amd64).
3. Una cuenta de usuario y la contraseña de root.
4. Acceso a Internet para descargar cosas.

## Paso 1: comprueba el ordenador

Abre una terminal y escribe:

```sh
freebsd-version -k
```

Deberías ver algo que empieza por `15.1`. Ahora comprueba el procesador:

```sh
grep 'VT-x' /var/run/dmesg.boot
```

Deberías ver una línea que contiene `EPT` y `UG`. Si no aparece, tu ordenador no puede ejecutar esto. Para aquí.

## Paso 2: consigue el código fuente de FreeBSD

La pieza nueva del núcleo hay que construirla para exactamente el FreeBSD que usas, así que necesitas su código fuente en `/usr/src`. Hazte root:

```sh
su -
```

Si `/usr/src/sys` ya existe, salta al paso 3. Si no:

```sh
fetch https://download.freebsd.org/releases/amd64/15.1-RELEASE/src.txz
tar -C / -xf src.txz
```

## Paso 3: prepara la «carpeta de recetas» del núcleo

Todavía como root:

```sh
cd /usr/src/sys/amd64/conf
config -d /tmp/kobj GENERIC
ls /tmp/kobj/opt_global.h
```

El último comando debe mostrar el nombre del archivo: eso significa que ha funcionado. Si usas tu propio núcleo en lugar de GENERIC, pon su nombre en lugar de `GENERIC`.

Ahora vuelve a ser tu usuario:

```sh
exit
```

## Paso 4: consigue este proyecto

Pon la carpeta del proyecto (`nested-bhyve-freebsd`) en algún lugar de tu carpeta personal, por ejemplo copiándola o con `git clone`. Luego entra en ella:

```sh
cd ~/nested-bhyve-freebsd
```

## Paso 5: constrúyelo

Como usuario normal (no root):

```sh
KERNBUILDDIR=/tmp/kobj sh build.sh
```

Tarda unos minutos. Al final dice `Built into .../stage`. Todavía no se ha instalado nada: todo está en la carpeta `stage`.

## Paso 6: comprueba lo que se ha construido

```sh
sh tests/freebsd/check-stage.sh
```

Cada línea debería empezar por `ok`. Si alguna empieza por `FAIL`, para y lee el mensaje.

## Paso 7: instálalo

Hazte root y ejecuta el instalador desde la carpeta del proyecto:

```sh
su -
cd /home/TUNOMBRE/nested-bhyve-freebsd
sh install.sh
```

Copia la pieza nueva del núcleo en `/boot/modules` y pone el bhyve nuevo en `/usr/local/nested-vmm`. Tu `/usr/sbin/bhyve` normal no se toca. También crea un grupo llamado `vmm`.

Añádete a ese grupo (cambia `TUNOMBRE`):

```sh
pw groupmod vmm -m TUNOMBRE
```

Cierra la sesión y vuelve a entrar para que el grupo tenga efecto.

## Paso 8: actívalo

Puedes hacerlo una vez a mano, o que ocurra en cada arranque.

**Una vez, a mano.** Instala polkit (pide la contraseña de administrador de forma segura):

```sh
pkg install polkit
```

Si el `vmm` antiguo está cargado, descárgalo como root. Hazlo solo cuando no haya máquinas virtuales en marcha:

```sh
kldunload vmm
```

Después, como tu usuario:

```sh
sh load.sh
```

Escribe la contraseña de administrador cuando te la pida.

**O bien, en cada arranque.** Como root:

```sh
sh install.sh --boot
```

Después reinicia.

Comprueba que está cargado:

```sh
kldstat | grep vmm-restore
```

## Paso 9: arranca el invitado externo

Necesitas una imagen de disco con FreeBSD (`disk.img`) y el firmware UEFI (`pkg install edk2-bhyve`). Como tu usuario:

```sh
/usr/local/nested-vmm/bin/bhyve -M -S -o x86.nested_virt=true \
  -c 2 -m 2G -H -s 0,hostbridge \
  -s 2,virtio-blk,/path/to/disk.img \
  -s 31,lpc -l com1,stdio \
  -l bootrom,/usr/local/share/uefi-firmware/BHYVE_UEFI_CODE.fd \
  guestname
```

- `-o x86.nested_virt=true` es el interruptor mágico que le da al invitado su propia caja.
- `-M` significa que la VM desaparece cuando cierras bhyve. Es el único tipo que puede crear un usuario normal.
- `-S` mantiene fijas las páginas físicas del invitado exterior. La virtualización anidada requiere memoria fijada.

## Paso 10: arranca el invitado interno

Dentro del invitado externo, usa el bhyve normal de FreeBSD como siempre: `kldload vmm` y luego arranca una VM con `bhyve`. El invitado externo usa un FreeBSD estándar: dentro no se instala nada de este proyecto.

## Cómo deshacerlo todo

Como root:

```sh
kldunload vmm-restore
rm /boot/modules/vmm-restore.ko
rm /usr/local/libexec/nested-vmm-load
rm /usr/local/share/polkit-1/actions/org.nestedbhyve.load.policy
rm -r /usr/local/nested-vmm
```

Si usaste `--boot`, borra estas tres líneas de `/boot/loader.conf`:

```
vmm_load="YES"
vmm_name="vmm-restore"
hw.vmm.vmx.vept_keep=1
```

Después, `kldload vmm` vuelve a cargar el módulo normal.

## Si algo sale mal

- **La construcción falla**: comprueba que `/usr/src` corresponde a tu versión de FreeBSD (paso 2) y que existe `/tmp/kobj/opt_global.h` (paso 3).
- **`load.sh` dice que hay otro vmm cargado**: ejecuta antes `kldunload vmm` como root.
- **El ordenador se cuelga o se reinicia**: es el riesgo del aviso del principio. Arranca normalmente y deshaz la instalación como se indica arriba.
- **Se cuelga al arrancar, después de usar `--boot`**: en el menú de arranque de FreeBSD elige «Escape to loader prompt» (tecla `3`), escribe `unset vmm_load` y luego `boot`. El ordenador arranca sin el módulo nuevo y puedes deshacer la instalación.
