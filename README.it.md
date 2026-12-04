# bhyve annidato, solo FreeBSD

[🇬🇧 English](README.md) · 🇮🇹 Italiano · [🇫🇷 Français](README.fr.md) · [🇩🇪 Deutsch](README.de.md) · [🇪🇸 Español](README.es.md)

Guida all'installazione passo passo, in parole semplici: [🇬🇧](docs/install-en.md) · [🇮🇹](docs/install-it.md) · [🇫🇷](docs/install-fr.md) · [🇩🇪](docs/install-de.md) · [🇪🇸](docs/install-es.md)

L'host è FreeBSD ed esegue bhyve. Il guest esterno è un FreeBSD standard che esegue il proprio bhyve, cioè il guest interno. L'hypervisor dell'host è `vmm-restore.ko`, compilato da questo albero. Il `/usr/sbin/bhyve` di sistema resta al suo posto. Il bhyve di questo albero si installa in `/usr/local/nested-vmm`.

I sorgenti sono i file del VMX annidato più i file di `vmm`, `libvmmapi`, `bhyve` e `bhyvectl` con cui vengono compilati. Gli header del kernel e `genassym.sh` vengono da `/usr/src` dell'host.

## Licenza

I file originali del progetto sono distribuiti con licenza BSD-2-Clause; vedere [`LICENSE`](LICENSE). I file FreeBSD importati mantengono gli avvisi e i termini in `src/COPYRIGHT` e nelle intestazioni dei singoli file. I file VMX derivati da ACRN mantengono gli avvisi BSD-3-Clause. Anche `src/contrib/lib9p` conserva i propri avvisi, inclusi i termini MIT di libixp. La licenza nella radice non sostituisce le licenze specifiche dei file.

> La versione di riferimento è quella inglese ([README.md](README.md)). In caso di differenze vale quella.

## Stato

| Passo | Stato |
|---|---|
| Sintassi shell, policy polkit, regole sui privilegi (`tests/lint.sh`) | Passa su Linux. |
| Controllo di compilazione contro gli header di FreeBSD 15.1 (`tests/syntax-15.1.sh`) | Passa su Linux con `gcc -fsyntax-only` contro `releng/15.1`: tutti i sorgenti del modulo, libvmmapi, bhyve, bhyvectl e l'helper di caricamento. Non è una compilazione vera: niente viene collegato, e FreeBSD compila con clang. I file del kernel usano le opzioni del GENERIC di release e falliscono sulle variabili inutilizzate, come farebbe una build del modulo con `-Werror`. |
| Compilazione su FreeBSD 15.1 (`build.sh`) | Non eseguita a mano. La esegue il job CI `freebsd-15-1` in una VM FreeBSD 15.1. |
| Installazione e caricamento in una VM di prova FreeBSD 15.1 | Caricamento riuscito. La VM di prova era a sua volta eseguita su Linux/KVM, quindi questo non verifica un host FreeBSD su hardware reale. |
| Primo guest FreeBSD annidato | Avviato e ha segnalato VMX, EPT e unrestricted guest. |
| Ulteriore guest annidato (L3) | Non funziona nel test: l’avvio ha causato il crash del kernel del primo guest FreeBSD annidato prima dell’avvio del firmware. |

**Uso previsto:** la configurazione obiettivo è un host FreeBSD reale che esegue un guest FreeBSD esterno, il quale avvia a sua volta il proprio guest bhyve. Il primo guest annidato è stato avviato nel nostro test FreeBSD virtualizzato; quindi ci si aspetta che questa configurazione funzioni su un host FreeBSD compatibile con hardware reale, ma non è ancora stata verificata lì. L’ulteriore tentativo L3 non rientra nel risultato atteso e resta non verificato: nel test ha causato il crash del kernel del guest. Sono richiesti Intel VT-x, EPT e unrestricted guest.

## Origine e ambito

Questo lavoro è partito dal codice per bhyve annidato pubblicato da Marietto2008. Il repository collegato [bhyve-nested-strumenti](https://github.com/Marietto2008/bhyve-nested-strumenti) contiene soprattutto strumenti di riproduzione e documentazione; le sue note sulla provenienza indicano come riferimento del codice del kernel e di bhyve il ramo complementare [`freebsd-src` `vmm-nested-16`](https://github.com/Marietto2008/freebsd-src/tree/vmm-nested-16), al commit [`ec105b0`](https://github.com/Marietto2008/freebsd-src/commit/ec105b041f7283b7a015c48b3ec9495bf7ec6b83).

Quel codice era rivolto a uno snapshot di sviluppo di FreeBSD `main` con `__FreeBSD_version` 1600028, descritto come 16-CURRENT. Non era una versione ufficiale FreeBSD 16.0. Il progetto originale comprendeva anche Windows, Hyper-V, WSL2, guest Linux e un acceleratore QEMU. Questo repository ha rimosso questi obiettivi e adattato il codice a FreeBSD 15.1-RELEASE, la [release di produzione più recente](https://www.freebsd.org/releases/) al 2026-12-03. L'ambito è limitato a FreeBSD e bhyve: un host FreeBSD e guest FreeBSD annidati. Non include l'acceleratore QEMU né i percorsi Windows, Linux o WSL2.

### Modifiche per compilare contro la 15.1

L'albero era il `vmm`/bhyve della 15.1 con delle modifiche, alcune delle quali usavano interfacce presenti solo in FreeBSD più recenti. Sono state corrette:

- `ppt.c` chiamava `pcie_flr_supported()`, che la 15.1 non ha. Ora controlla da solo il bit di capacità FLR PCIe.
- `vmx_nested.c` usava `UINT_MAX` senza `<sys/limits.h>`, che una compilazione del kernel 15.1 non include implicitamente.
- `vmm.c` e `vmx.c` chiamavano `lapic_ipi_alloc()` con due argomenti. La 15.1 ha la forma a un argomento.
- `vtd.c`, `amdvi_hw.c` e `ivrs_drv.c` assegnavano `PHYS_TO_DMAP()` a puntatori senza cast. Nella 15.1 restituisce `vm_offset_t`.
- `share/mk/src.libnames.mk` trattava `lib9p` come libreria privata (`-lprivate9p`). La 15.1 la installa come `lib9p`.
- bhyve ora prende ACPICA e `x86/include/apicreg.h` dal `SYSDIR` dell'host, dopo gli header di questo albero. `build.sh` passa `SYSDIR`.
- bhyve e bhyvectl ora includono il `<vmmapi.h>` di questo albero, non quello dell'host.
- `pci_virtio_scsi.c` usava `strtonumx()` e `__maybe_unused`. Ora ha un parser locale in base 0 e usa `__unused`.
- L'helper di root chiamava `modfind()` senza `<sys/module.h>`.
- `vmx.c` aveva perso `__diagused` su una variabile letta solo da `KASSERT`: una build di release (senza `INVARIANTS`) con `-Werror` fallisce.
- `pci_xhci.c` usava `XHCI_HCCPARAMS1`, che `xhcireg.h` della 15.1 non definisce. L'albero lo nascondeva includendo copie più recenti di `sys/dev/e1000`, `sys/dev/mii` e `sys/dev/usb`. Quelle copie sono state tolte; bhyve prende quegli header dal `SYSDIR` dell'host.

### Correzioni di sicurezza riprese dalla 15.1

Il codice incluso è precedente a questi commit della 15.1. Ora sono nell'albero:

- `efbb1613` (FreeBSD-SA-26:84.vmm): una scrittura del guest di bit riservati in `TSC_AUX` arrivava all'MSR dell'host. Lo stesso valore poteva arrivare anche da una lista di caricamento MSR di VM-entry o VM-exit di L1; vedi Sicurezza.
- `32b2ee469`: gestione dell'event ring xHCI (`pci_xhci.c` ora è quello della 15.1).
- `febb02e3`: gestione del ridimensionamento del framebuffer (`pci_fbuf.c`, `rfb.c`, `bhyvegc.h` ora sono quelli della 15.1).
- `016433c7`: validazione dei descrittori di stream HDA, unita alla modifica di questo albero che trasforma in errori gli assert provocabili dal guest.

### Sostituti per la 15.1

La 15.1 non ha alcune interfacce del kernel per cui questo codice `vmm` è stato scritto. Il modulo usa invece dei sostituti locali:

- Il gruppo `vmm` ha gid 978, definito nel modulo. La 15.1 non ha `GID_VMM`.
- `PRIV_VMM_CREATE` e `PRIV_VMM_DESTROY` valgono 711 e 712, definiti nel modulo. Nella 15.1 `priv_check` concede i privilegi sconosciuti all'uid 0 e li nega a tutti gli altri, quindi creare una VM fuori dalla modalità monitor richiede root.
- Il conteggio delle VM per utente è tenuto dentro il modulo, non in `struct uidinfo`.
- I rifiuti restituiscono un errno semplice. Non c'è una categoria di errore estesa.

### Rimosso

- La modalità acceleratore QEMU: `VM_SET_FLAGS`/`VM_GET_FLAGS`, `VM_RESET_INPLACE`, `VM_LAPIC_SET_STATE`/`GET_STATE`, `VM_LAPIC_CLEAR_IRR`, i percorsi `VM_OP_F_*` nel kernel e le chiamate corrispondenti di libvmmapi. bhyve non li usava. Vedi Sicurezza per il motivo.
- Il debug per Windows e Hyper-V: la cattura SynIC di Hyper-V (`hw.vmm.vmx.diag_vec`), l'intercettazione del vettore 30 su ogni VM e il tracciamento delle iniezioni `hw.vmm.vmx.debug_trace` / `dbg_*`, che a ogni ingresso nella VM confrontava indirizzi fissi di un kernel guest.
- I sorgenti inclusi di e1000 (compreso un driver VF per Hyper-V), mii e controller USB. Nessuno veniva compilato.
- La firma hypervisor di CPUID è di nuovo `bhyve bhyve `, con l'extended destination ID nel bit 0, come nella 15.1. Era `KVMKVMKVM`.

I commenti che nominano Windows o Hyper-V descrivono correzioni VMX generiche trovate con quell'L1. I percorsi del codice non sono specifici di Windows.

### Problemi noti

- `vmx_nested.c` e `vmx_vept.c` contengono ancora molto codice diagnostico (registratori, sonde, amplificatori di migrazione forzata), intrecciato con il percorso delle uscite annidate. È spento per impostazione predefinita e i sysctl che espongono lo stato dei guest richiedono privilegi. Toglierlo richiede prove su un host FreeBSD.
- I nomi di alcuni sysctl diagnostici sono cambiati con la traduzione degli identificatori italiani (per esempio `vept_keep_rientro` ora è `vept_keep_reentry`, `vept_vecchia_*` ora è `vept_stale_*`). `hw.vmm.vmx.vept_keep`, che l'helper di caricamento imposta, non è cambiato.

## Host

- FreeBSD 15.1-RELEASE su amd64, Intel VT-x con EPT e unrestricted guest. Il modulo è compilato contro `/usr/src` di quel kernel. Un'altra release può non compilare o rifiutare il modulo.
- `/usr/src` del kernel in esecuzione e una directory obj del kernel con `opt_global.h`: un `buildkernel` completato, oppure una preparata con `config -d DIR GENERIC` (come fa la CI).
- Un compilatore C. `edk2-bhyve` se il guest avvia in UEFI.
- Il pacchetto `polkit` e un agente polkit, per `load.sh`.
- Una macchina che si può permettere di andare in crash. Caricare questo modulo sostituisce `vmm`.
- Il gruppo `vmm` con gid 978. `install.sh` lo crea se quel gid è libero. I membri del gruppo possono aprire `/dev/vmmctl`.

## Compilazione

`build.sh` compila in `stage/` e non copia niente in `/boot` o `/usr`.

```sh
KERNBUILDDIR=/usr/obj/usr/src/amd64.amd64/sys/YOURKERNEL sh build.sh
```

`KERNBUILDDIR` è la directory obj del kernel in esecuzione. `SYSDIR` vale per difetto `/usr/src/sys`. `PREFIX` vale per difetto `/usr/local/nested-vmm`. bhyve è collegato con un rpath `$PREFIX/lib`, e quel percorso viene scritto in `stage/PREFIX`. Cambiate `PREFIX` prima di compilare, non dopo.

Dopo la compilazione si può controllare il risultato senza caricare niente:

```sh
sh tests/freebsd/check-stage.sh
```

Controlla che ogni simbolo richiesto dal modulo sia esportato dal kernel in esecuzione, che bhyve e bhyvectl trovino le loro librerie e, da root, che l'helper rifiuti gli argomenti sbagliati.

## Installazione

Da root:

```sh
sh install.sh
```

Copia:

| da `stage/` | a |
|---|---|
| `vmm-restore.ko` | `/boot/kernel/vmm-restore.ko` |
| `libexec/nested-vmm-load` | `/usr/local/libexec/nested-vmm-load` |
| `share/polkit-1/actions/org.nestedbhyve.load.policy` | `/usr/local/share/polkit-1/actions/` |
| `bin/bhyve`, `bin/bhyvectl`, `lib/libvmmapi.so*` | il prefisso registrato in `stage/PREFIX` |

`install.sh` non accetta percorsi. `sh install.sh --boot` aggiunge anche queste righe a `/boot/loader.conf`, e si ferma se una delle chiavi ha già un valore diverso:

```
vmm_load="YES"
vmm_name="vmm-restore"
hw.vmm.vmx.vept_keep=1
```

Non fate eseguire `install.sh` da pkexec. Lo script sta in questo albero, che l'account che l'ha compilato può modificare.

## Caricamento

Un amministratore esegue:

```sh
sh load.sh
```

Equivale a `pkexec /usr/local/libexec/nested-vmm-load load`. polkit chiede l'autenticazione da amministratore. L'helper gira come root e fa due cose: carica `vmm-restore` e imposta `hw.vmm.vmx.vept_keep=1`. Si rifiuta di partire se è già caricato un altro `vmm`. Non accetta percorsi né altri sysctl. `load.sh` non è il programma eseguito da pkexec.

`hw.vmm.vmx.vept_keep=1` viene letto alla creazione di una VM annidata. Con `--boot` il loader carica il modulo all'avvio, e il passo polkit serve solo per caricarlo senza riavviare.

Se è caricato un altro `vmm` e nessuna VM è in esecuzione, scaricatelo prima di `load.sh`:

```sh
kldunload vmm
```

Questo comando è da root. L'helper non scarica moduli al posto vostro.

## Avviare un guest annidato

L'utente deve essere nel gruppo `vmm`. `-M` è la modalità monitor. Un utente non privilegiato può creare una VM solo così, e la VM viene distrutta quando bhyve termina. Usate il bhyve di questo albero, non `/usr/sbin/bhyve`.

```sh
/usr/local/nested-vmm/bin/bhyve -M -S -o x86.nested_virt=true \
  -c 2 -m 2G -H -s 0,hostbridge \
  -s 2,virtio-blk,/path/to/disk.img \
  -s 31,lpc -l com1,stdio \
  -l bootrom,/usr/local/share/uefi-firmware/BHYVE_UEFI_CODE.fd \
  guestname
```

`-S` blocca la memoria del guest esterno affinché le sue pagine fisiche restino fisse. La virtualizzazione annidata richiede memoria bloccata.

L'immagine disco e il firmware devono essere leggibili da quell'utente. Il percorso del firmware è il solito file di `edk2-bhyve`. Una jail con `allow.vmm` può eseguire VM normali. Il VMX annidato richiede anche `allow.vmm_nested`.

## Cosa resta da root

`install.sh` è root perché scrive in `/boot/kernel` e `/usr/local`. `load.sh` è un amministratore che si autentica con polkit. Il processo dell'helper è root. Avviare il guest lo fa un utente del gruppo `vmm`.

## Sicurezza

- `/dev/vmmctl` è 0660 root:vmm. Il nodo di una VM è 0600 e appartiene a chi l'ha creata. `/dev/pptN` (accesso alle BAR da userland) è 0600 root.
- La modalità QEMU permetteva a qualunque utente in grado di aprire il nodo di una VM di passare una VM in esecuzione in modalità QEMU con `VM_SET_FLAGS`. Quell'ioctl non prendeva lock e liberava i timer del kernel (vatpit, vhpet, vrtc, vpmtmr) mentre vCPU e altri ioctl potevano ancora usarli; togliendo di nuovo il flag, la distruzione della VM chiamava `vrtc_cleanup(NULL)`. Entrambi sono crash del kernel dell'host da parte di un utente del gruppo `vmm`. La modalità è stata rimossa.
- Le liste di caricamento MSR di VM-entry e VM-exit di L1 sono controllate prima che un valore raggiunga un MSR dell'host. Vengono verificati indirizzo, dimensione e calcolo dell'intervallo della lista, oltre agli indirizzi canonici per `LSTAR`, `CSTAR` e `KGSBASE`, ai bit riservati per `TSC_AUX` e `SF_MASK`, e ai tipi di memoria validi per `PAT`. Una voce non valida fa fallire l'ingresso nella VM, come sull'hardware.
- I sysctl diagnostici che espongono lo stato dei guest (`hw.vmm.vmx.nested_hcall_*`, `nested_diag_pfrec_dump`, `nested_diag_viol01`, `nested_diag_e0*`, `nested_diag_q48`) richiedono privilegi per essere letti. Il registratore delle hypercall (`hw.vmm.vmx.nested_hcall_reg`) è spento per impostazione predefinita. Prima di questa modifica era acceso e leggibile da qualunque utente locale.
- Alcune diagnostiche, se accese, stampano indirizzi dei guest nel buffer dei messaggi del kernel. Con `security.bsd.unprivileged_read_msgbuf=1` gli altri utenti possono leggerli.
- L'utente che compila controlla cosa `install.sh` copia in `/boot/kernel`, quindi compilare richiede la stessa fiducia che installare. `install.sh` non segue i link simbolici quando cambia i permessi.
- `vmx_vept.c` (shadow EPT) è il codice più rischioso: un errore lì corrompe la memoria del guest annidato. Non è mai stato sottoposto a fuzzing.

## Test e CI

| Script | Dove | Cosa |
|---|---|---|
| `tests/lint.sh` | ovunque | sintassi shell, shellcheck, policy polkit, regole su helper e pkexec, sostituti 15.1, le correzioni di sicurezza sopra, controllo dei privilegi sui sysctl con stato dei guest, niente modalità QEMU né driver inclusi, niente italiano in commenti, stringhe o identificatori |
| `tests/syntax-15.1.sh` | Linux o FreeBSD | `gcc -fsyntax-only` di ogni sorgente contro un checkout di `releng/15.1` (`FREEBSD_SRC=...`, oppure ne clona uno) |
| `tests/freebsd/check-stage.sh` | FreeBSD 15.1, dopo `build.sh` | i simboli del modulo si risolvono nel kernel in esecuzione, le librerie si trovano, gestione degli argomenti dell'helper |

GitHub Actions in `.github/workflows/`:

- `build.yml`: lint, il controllo di sintassi 15.1, e `build.sh` + `check-stage.sh` in una VM FreeBSD 15.1 (`vmactions/freebsd-vm`). Il job nella VM non carica il modulo.
- `security.yml`: `tests/lint.sh`, semgrep e flawfinder (rapporti SARIF disponibili come artefatti scaricabili del workflow), cppcheck (bloccante sull'helper, solo rapporto sui file del kernel) e una ricerca di segreti con gitleaks. Gira anche ogni settimana.
