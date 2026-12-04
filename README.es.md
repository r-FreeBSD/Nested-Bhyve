# bhyve anidado, solo FreeBSD

[🇬🇧 English](README.md) · [🇮🇹 Italiano](README.it.md) · [🇫🇷 Français](README.fr.md) · [🇩🇪 Deutsch](README.de.md) · 🇪🇸 Español

Guía de instalación paso a paso, en lenguaje sencillo: [🇬🇧](docs/install-en.md) · [🇮🇹](docs/install-it.md) · [🇫🇷](docs/install-fr.md) · [🇩🇪](docs/install-de.md) · [🇪🇸](docs/install-es.md)

El anfitrión es FreeBSD y ejecuta bhyve. El invitado externo es un FreeBSD estándar que ejecuta su propio bhyve, es decir, el invitado interno. El hipervisor del anfitrión es `vmm-restore.ko`, compilado desde este árbol. El `/usr/sbin/bhyve` del sistema se queda donde está. El bhyve de este árbol se instala en `/usr/local/nested-vmm`.

Las fuentes son los archivos del VMX anidado, más los archivos de `vmm`, `libvmmapi`, `bhyve` y `bhyvectl` con los que se compilan. Las cabeceras del núcleo y `genassym.sh` vienen del `/usr/src` del anfitrión.

## Licencia

Los archivos propios del proyecto se ofrecen bajo BSD-2-Clause; consulta [`LICENSE`](LICENSE). Los archivos de FreeBSD conservan los avisos y términos de `src/COPYRIGHT` y de sus encabezados. Los archivos VMX derivados de ACRN conservan sus avisos BSD-3-Clause. `src/contrib/lib9p` también conserva sus avisos específicos, incluidos los términos MIT de libixp. La licencia raíz no sustituye esas licencias por archivo.

> La versión de referencia es la inglesa ([README.md](README.md)). Si hay diferencias, vale esa.

## Estado

| Paso | Estado |
|---|---|
| Sintaxis de shell, política de polkit, reglas de privilegios (`tests/lint.sh`) | Pasa en Linux. |
| Comprobación de compilación contra las cabeceras de FreeBSD 15.1 (`tests/syntax-15.1.sh`) | Pasa en Linux con `gcc -fsyntax-only` contra `releng/15.1`: todas las fuentes del módulo, libvmmapi, bhyve, bhyvectl y el ayudante de carga. No es una compilación real: no se enlaza nada, y FreeBSD compila con clang. Los archivos del kernel usan las opciones del GENERIC de release y fallan con variables sin usar, como lo haría una compilación del módulo con `-Werror`. |
| Compilación en FreeBSD 15.1 (`build.sh`) | No se ha ejecutado a mano. La ejecuta el job de CI `freebsd-15-1` en una VM FreeBSD 15.1. |
| Instalación y carga en una VM de prueba FreeBSD 15.1 | Se cargó correctamente. La propia VM de prueba se ejecutaba sobre Linux/KVM, así que esto no verifica un anfitrión FreeBSD sobre hardware real. |
| Primer invitado FreeBSD anidado | Arrancó e informó de VMX, EPT y unrestricted guest. |
| Otro nivel de invitado (L3) | No funciona en la prueba: al iniciarlo, el kernel del primer invitado FreeBSD anidado se bloqueó antes de iniciar el firmware. |

**Uso esperado:** La configuración objetivo es un anfitrión FreeBSD real con un invitado FreeBSD externo que ejecuta su propio invitado bhyve. El primer invitado anidado arrancó en nuestra prueba de FreeBSD virtualizado, por lo que se espera que esta configuración funcione en un anfitrión FreeBSD compatible sobre hardware real; aún no se ha verificado allí. El intento adicional de L3 no forma parte de ese resultado esperado y sigue sin verificarse: en la prueba bloqueó el kernel del invitado. Se requiere Intel VT-x, EPT y unrestricted guest.

## Origen y alcance

Este trabajo comenzó a partir del código de bhyve anidado publicado por Marietto2008. El repositorio enlazado [bhyve-nested-strumenti](https://github.com/Marietto2008/bhyve-nested-strumenti) contiene principalmente herramientas de reproducción y documentación; sus notas de procedencia identifican la rama complementaria [`freebsd-src` `vmm-nested-16`](https://github.com/Marietto2008/freebsd-src/tree/vmm-nested-16), en el commit [`ec105b0`](https://github.com/Marietto2008/freebsd-src/commit/ec105b041f7283b7a015c48b3ec9495bf7ec6b83), como referencia del código del kernel y bhyve.

Ese código apuntaba a una instantánea de desarrollo de FreeBSD `main` con `__FreeBSD_version` 1600028, descrita como 16-CURRENT. No era una versión oficial FreeBSD 16.0. El proyecto original también abarcaba Windows, Hyper-V, WSL2, invitados Linux y un acelerador QEMU. Este repositorio eliminó esos objetivos y adaptó el código a FreeBSD 15.1-RELEASE, la [versión de producción más reciente](https://www.freebsd.org/releases/) al 2026-12-03. Su alcance se limita a FreeBSD y bhyve: un anfitrión FreeBSD e invitados FreeBSD anidados. No incluye el acelerador QEMU ni las rutas de Windows, Linux o WSL2.

### Cambios para que compile contra la 15.1

El árbol era el `vmm`/bhyve de la 15.1 con cambios, algunos de los cuales usaban interfaces que solo existen en FreeBSD más recientes. Se corrigió lo siguiente:

- `ppt.c` llamaba a `pcie_flr_supported()`, que la 15.1 no tiene. Ahora comprueba por sí mismo el bit de capacidad FLR de PCIe.
- `vmx_nested.c` usaba `UINT_MAX` sin `<sys/limits.h>`, que una compilación del núcleo 15.1 no incluye de forma implícita.
- `vmm.c` y `vmx.c` llamaban a `lapic_ipi_alloc()` con dos argumentos. La 15.1 tiene la forma de un argumento.
- `vtd.c`, `amdvi_hw.c` e `ivrs_drv.c` asignaban `PHYS_TO_DMAP()` a punteros sin conversión. En la 15.1 devuelve `vm_offset_t`.
- `share/mk/src.libnames.mk` trataba `lib9p` como biblioteca privada (`-lprivate9p`). La 15.1 la instala como `lib9p`.
- bhyve ahora toma ACPICA y `x86/include/apicreg.h` del `SYSDIR` del anfitrión, después de las cabeceras de este árbol. `build.sh` pasa `SYSDIR`.
- bhyve y bhyvectl ahora incluyen el `<vmmapi.h>` de este árbol, no el del anfitrión.
- `pci_virtio_scsi.c` usaba `strtonumx()` y `__maybe_unused`. Ahora tiene un analizador local en base 0 y usa `__unused`.
- El ayudante de root llamaba a `modfind()` sin `<sys/module.h>`.
- `vmx.c` había perdido `__diagused` en una variable que solo lee `KASSERT`: una compilación de release (sin `INVARIANTS`) con `-Werror` falla.
- `pci_xhci.c` usaba `XHCI_HCCPARAMS1`, que el `xhcireg.h` de la 15.1 no define. El árbol lo ocultaba incluyendo copias más nuevas de `sys/dev/e1000`, `sys/dev/mii` y `sys/dev/usb`. Esas copias se quitaron; bhyve lee esas cabeceras del `SYSDIR` del anfitrión.

### Correcciones de seguridad tomadas de la 15.1

El código incluido es anterior a estos commits de la 15.1. Ahora están en el árbol:

- `efbb1613` (FreeBSD-SA-26:84.vmm): una escritura del invitado con bits reservados en `TSC_AUX` llegaba al MSR del anfitrión. El mismo valor también podía llegar por una lista de carga de MSR de VM-entry o VM-exit de L1; ver Seguridad.
- `32b2ee469`: manejo del anillo de eventos xHCI (`pci_xhci.c` es ahora el de la 15.1).
- `febb02e3`: manejo del redimensionado del framebuffer (`pci_fbuf.c`, `rfb.c`, `bhyvegc.h` son ahora los de la 15.1).
- `016433c7`: validación de los descriptores de flujo HDA, combinada con el cambio de este árbol que convierte en errores los asserts que el invitado puede provocar.

### Sustitutos para la 15.1

A la 15.1 le faltan algunas interfaces del núcleo para las que se escribió este código `vmm`. El módulo usa en su lugar sustitutos locales:

- El grupo `vmm` tiene el gid 978, definido en el módulo. La 15.1 no tiene `GID_VMM`.
- `PRIV_VMM_CREATE` y `PRIV_VMM_DESTROY` valen 711 y 712, definidos en el módulo. En la 15.1, `priv_check` concede los privilegios desconocidos al uid 0 y se los niega a todos los demás, así que crear una VM fuera del modo monitor requiere root.
- El número de VM por usuario se cuenta dentro del módulo, no en `struct uidinfo`.
- Los rechazos devuelven un errno simple. No hay categoría de error extendida.

### Eliminado

- El modo acelerador de QEMU: `VM_SET_FLAGS`/`VM_GET_FLAGS`, `VM_RESET_INPLACE`, `VM_LAPIC_SET_STATE`/`GET_STATE`, `VM_LAPIC_CLEAR_IRR`, las rutas `VM_OP_F_*` del kernel y las llamadas correspondientes de libvmmapi. bhyve no las usaba. Ver Seguridad para el motivo.
- La depuración para Windows y Hyper-V: la captura SynIC de Hyper-V (`hw.vmm.vmx.diag_vec`), la intercepción del vector 30 en cada VM y el rastreo de inyecciones `hw.vmm.vmx.debug_trace` / `dbg_*`, que en cada entrada a la VM comparaba direcciones fijas de un kernel invitado.
- Las fuentes incluidas de e1000 (con un controlador VF para Hyper-V), mii y controladores USB. Ninguna se compilaba.
- La firma de hipervisor de CPUID vuelve a ser `bhyve bhyve `, con el extended destination ID en el bit 0, como en la 15.1. Era `KVMKVMKVM`.

Los comentarios que nombran Windows o Hyper-V describen correcciones VMX genéricas encontradas con ese L1. Las rutas de código no son específicas de Windows.

### Problemas conocidos

- `vmx_nested.c` y `vmx_vept.c` todavía tienen mucho código de diagnóstico (grabadores, sondas, amplificadores de migración forzada), entrelazado con la ruta de las salidas anidadas. Está apagado por defecto y los sysctl que exponen el estado de los invitados exigen privilegios. Quitarlo requiere pruebas en un anfitrión FreeBSD.
- Los nombres de algunos sysctl de diagnóstico cambiaron al traducir los identificadores italianos (por ejemplo `vept_keep_rientro` ahora es `vept_keep_reentry`, `vept_vecchia_*` ahora es `vept_stale_*`). `hw.vmm.vmx.vept_keep`, que fija el ayudante de carga, no cambió.

## Anfitrión

- FreeBSD 15.1-RELEASE en amd64, Intel VT-x con EPT y unrestricted guest. El módulo se compila contra el `/usr/src` de ese núcleo. Con otra versión puede fallar la compilación o rechazarse el módulo.
- El `/usr/src` del núcleo en ejecución, y un directorio obj del núcleo que tenga `opt_global.h`: un `buildkernel` terminado, o uno preparado con `config -d DIR GENERIC` (lo que hace la CI).
- Un compilador de C. `edk2-bhyve` si el invitado arranca con UEFI.
- El paquete `polkit` y un agente de polkit, para `load.sh`.
- Una máquina que se pueda colgar sin problema. Cargar este módulo sustituye a `vmm`.
- El grupo `vmm` con el gid 978. `install.sh` lo crea si ese gid está libre. Los miembros de ese grupo pueden abrir `/dev/vmmctl`.

## Compilación

`build.sh` compila en `stage/` y no copia nada en `/boot` ni en `/usr`.

```sh
KERNBUILDDIR=/usr/obj/usr/src/amd64.amd64/sys/YOURKERNEL sh build.sh
```

`KERNBUILDDIR` es el directorio obj del núcleo en ejecución. `SYSDIR` vale por defecto `/usr/src/sys`. `PREFIX` vale por defecto `/usr/local/nested-vmm`. bhyve se enlaza con un rpath `$PREFIX/lib`, y esa ruta se escribe en `stage/PREFIX`. Cambie `PREFIX` antes de compilar, no después.

Después de compilar puede comprobar el resultado sin cargar nada:

```sh
sh tests/freebsd/check-stage.sh
```

Comprueba que cada símbolo que necesita el módulo lo exporta el núcleo en ejecución, que bhyve y bhyvectl encuentran sus bibliotecas y, como root, que el ayudante rechaza argumentos incorrectos.

## Instalación

Como root:

```sh
sh install.sh
```

Esto copia:

| desde `stage/` | a |
|---|---|
| `vmm-restore.ko` | `/boot/kernel/vmm-restore.ko` |
| `libexec/nested-vmm-load` | `/usr/local/libexec/nested-vmm-load` |
| `share/polkit-1/actions/org.nestedbhyve.load.policy` | `/usr/local/share/polkit-1/actions/` |
| `bin/bhyve`, `bin/bhyvectl`, `lib/libvmmapi.so*` | el prefijo guardado en `stage/PREFIX` |

`install.sh` no acepta rutas. `sh install.sh --boot` también añade estas líneas a `/boot/loader.conf`, y se detiene si alguna de las claves ya tiene otro valor:

```
vmm_load="YES"
vmm_name="vmm-restore"
hw.vmm.vmx.vept_keep=1
```

No haga que pkexec ejecute `install.sh`. El script está en este árbol, que la cuenta que lo compiló puede modificar.

## Carga

Un administrador ejecuta:

```sh
sh load.sh
```

Equivale a `pkexec /usr/local/libexec/nested-vmm-load load`. polkit pide autenticación de administrador. El ayudante se ejecuta como root y hace dos cosas: carga `vmm-restore` y fija `hw.vmm.vmx.vept_keep=1`. Se niega a arrancar si ya hay otro `vmm` cargado. No acepta rutas ni otros sysctl. `load.sh` no es el programa que ejecuta pkexec.

`hw.vmm.vmx.vept_keep=1` se lee al crear una VM anidada. Con `--boot`, el cargador carga el módulo al arrancar, y el paso de polkit solo hace falta para cargarlo sin reiniciar.

Si hay otro `vmm` cargado y no se está ejecutando ninguna VM, descárguelo antes de `load.sh`:

```sh
kldunload vmm
```

Ese comando es de root. El ayudante no descarga módulos por usted.

## Ejecutar un invitado anidado

El usuario debe estar en el grupo `vmm`. `-M` es el modo monitor. Un usuario sin privilegios solo puede crear una VM así, y la VM se destruye cuando bhyve termina. Use el bhyve de este árbol, no `/usr/sbin/bhyve`.

```sh
/usr/local/nested-vmm/bin/bhyve -M -S -o x86.nested_virt=true \
  -c 2 -m 2G -H -s 0,hostbridge \
  -s 2,virtio-blk,/path/to/disk.img \
  -s 31,lpc -l com1,stdio \
  -l bootrom,/usr/local/share/uefi-firmware/BHYVE_UEFI_CODE.fd \
  guestname
```

`-S` fija la memoria del invitado exterior para que sus páginas físicas no cambien. La virtualización anidada requiere memoria fijada.

La imagen de disco y el firmware deben poder ser leídos por ese usuario. La ruta del firmware es el archivo habitual de `edk2-bhyve`. Una jail con `allow.vmm` puede ejecutar VM normales. El VMX anidado necesita además `allow.vmm_nested`.

## Qué sigue siendo root

`install.sh` es root porque escribe en `/boot/kernel` y en `/usr/local`. `load.sh` es un administrador que se autentica con polkit. El proceso del ayudante es root. El invitado lo arranca un usuario del grupo `vmm`.

## Seguridad

- `/dev/vmmctl` es 0660 root:vmm. El nodo de una VM es 0600 y pertenece a quien la creó. `/dev/pptN` (acceso a las BAR desde el espacio de usuario) es 0600 root.
- El modo QEMU permitía a cualquier usuario capaz de abrir el nodo de una VM pasar una VM en ejecución a modo QEMU con `VM_SET_FLAGS`. Ese ioctl no tomaba bloqueos y liberaba los temporizadores del kernel (vatpit, vhpet, vrtc, vpmtmr) mientras las vCPU y otros ioctl aún podían usarlos; al quitar de nuevo la bandera, la destrucción de la VM llamaba a `vrtc_cleanup(NULL)`. Ambos son caídas del kernel del anfitrión provocadas por un usuario del grupo `vmm`. El modo se ha eliminado.
- Las listas de carga de MSR de VM-entry y VM-exit de L1 se validan antes de que un valor llegue a un MSR del anfitrión. Se comprueban la dirección, el tamaño y el cálculo del rango de la lista, además de las direcciones canónicas para `LSTAR`, `CSTAR` y `KGSBASE`, los bits reservados para `TSC_AUX` y `SF_MASK`, y los tipos de memoria válidos para `PAT`. Una entrada no válida hace fallar la entrada a la VM, como en el hardware.
- Los sysctl de diagnóstico que muestran el estado de los invitados (`hw.vmm.vmx.nested_hcall_*`, `nested_diag_pfrec_dump`, `nested_diag_viol01`, `nested_diag_e0*`, `nested_diag_q48`) requieren privilegios para leerse. El registrador de hypercalls (`hw.vmm.vmx.nested_hcall_reg`) está desactivado por defecto. Antes de este cambio estaba activo y cualquier usuario local podía leerlo.
- Algunos diagnósticos, si se activan, escriben direcciones de los invitados en el búfer de mensajes del núcleo. Con `security.bsd.unprivileged_read_msgbuf=1`, otros usuarios pueden leerlas.
- Quien compila decide qué copia `install.sh` en `/boot/kernel`, así que compilar exige la misma confianza que instalar. `install.sh` no sigue enlaces simbólicos al cambiar permisos.
- `vmx_vept.c` (shadow EPT) es el código más arriesgado: un error ahí corrompe la memoria del invitado anidado. Nunca se ha probado con fuzzing.

## Pruebas y CI

| Script | Dónde | Qué |
|---|---|---|
| `tests/lint.sh` | en cualquier sitio | sintaxis de shell, shellcheck, política de polkit, reglas del ayudante y de pkexec, sustitutos 15.1, las correcciones de seguridad de arriba, comprobación de privilegios en los sysctl con estado de invitados, sin modo QEMU ni controladores incluidos, nada de italiano en comentarios, cadenas o identificadores |
| `tests/syntax-15.1.sh` | Linux o FreeBSD | `gcc -fsyntax-only` de cada fuente contra un checkout de `releng/15.1` (`FREEBSD_SRC=...`, o clona uno) |
| `tests/freebsd/check-stage.sh` | FreeBSD 15.1, después de `build.sh` | los símbolos del módulo se resuelven en el núcleo en ejecución, se encuentran las bibliotecas, manejo de argumentos del ayudante |

GitHub Actions en `.github/workflows/`:

- `build.yml`: lint, la comprobación de sintaxis 15.1, y `build.sh` + `check-stage.sh` en una VM FreeBSD 15.1 (`vmactions/freebsd-vm`). El job de la VM no carga el módulo.
- `security.yml`: `tests/lint.sh`, semgrep y flawfinder (informes SARIF disponibles como artefactos descargables del flujo de trabajo), cppcheck (bloqueante en el ayudante, solo informe en los archivos del kernel) y una búsqueda de secretos con gitleaks. También se ejecuta cada semana.
