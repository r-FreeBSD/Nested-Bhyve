# Installare bhyve annidato, spiegato in modo semplice

[🇬🇧 English](install-en.md) · 🇮🇹 Italiano · [🇫🇷 Français](install-fr.md) · [🇩🇪 Deutsch](install-de.md) · [🇪🇸 Español](install-es.md)

## Che cos'è?

Immagina una scatola che può contenere un computer finto più piccolo. Quella scatola è **bhyve**, il programma di FreeBSD per le macchine virtuali. Di solito il computer finto dentro la scatola non può aprire una scatola tutta sua. Questo progetto lo rende possibile: anche il computer finto ottiene la sua scatola. Si chiama virtualizzazione **annidata**:

- **Host**: il tuo computer vero, con FreeBSD 15.1.
- **Guest esterno**: una macchina virtuale FreeBSD sull'host.
- **Guest interno**: una macchina virtuale che gira dentro il guest esterno.

Per farlo si sostituisce un pezzo del kernel di FreeBSD (il modulo `vmm`) con uno nuovo chiamato `vmm-restore`.

> **Stato dei test:** abbiamo caricato questo modulo in una VM di prova FreeBSD 15.1 eseguita su Linux/KVM, e il suo primo guest FreeBSD annidato è stato avviato. Questo fa pensare che la configurazione prevista dovrebbe funzionare su un host FreeBSD compatibile con hardware reale, ma non è ancora stata verificata. Il tentativo di avviare un ulteriore guest (L3) ha causato il crash del primo guest annidato prima dell’avvio del firmware. L3 non è quindi considerato funzionante. Vedi lo [stato del progetto](../README.md#status).

## Cosa serve

1. Un computer con processore **Intel** che supporti VT-x con EPT. AMD non funziona.
2. **FreeBSD 15.1-RELEASE** installato, a 64 bit (amd64).
3. Un account utente e la password di root.
4. Una connessione a Internet per scaricare.

## Passo 1: controlla il computer

Apri un terminale e scrivi:

```sh
freebsd-version -k
```

Dovresti vedere qualcosa che inizia con `15.1`. Ora controlla il processore:

```sh
grep 'VT-x' /var/run/dmesg.boot
```

Dovresti vedere una riga che contiene `EPT` e `UG`. Se non c'è, il tuo computer non può farlo funzionare. Fermati qui.

## Passo 2: procurati il codice sorgente di FreeBSD

Il nuovo pezzo di kernel va costruito per esattamente il FreeBSD che stai usando, quindi serve il suo codice sorgente in `/usr/src`. Diventa root:

```sh
su -
```

Se `/usr/src/sys` esiste già, salta al passo 3. Altrimenti:

```sh
fetch https://download.freebsd.org/releases/amd64/15.1-RELEASE/src.txz
tar -C / -xf src.txz
```

## Passo 3: prepara la "cartella delle ricette" del kernel

Sempre da root:

```sh
cd /usr/src/sys/amd64/conf
config -d /tmp/kobj GENERIC
ls /tmp/kobj/opt_global.h
```

L'ultimo comando deve stampare il nome del file: vuol dire che ha funzionato. Se usi un kernel tuo invece di GENERIC, metti il suo nome al posto di `GENERIC`.

Ora torna a essere il tuo utente:

```sh
exit
```

## Passo 4: procurati questo progetto

Metti la cartella del progetto (`nested-bhyve-freebsd`) da qualche parte nella tua home, per esempio copiandola o con `git clone`. Poi entraci:

```sh
cd ~/nested-bhyve-freebsd
```

## Passo 5: costruiscilo

Come utente normale (non root):

```sh
KERNBUILDDIR=/tmp/kobj sh build.sh
```

Ci vuole qualche minuto. Alla fine scrive `Built into .../stage`. Non è ancora installato niente: è tutto nella cartella `stage`.

## Passo 6: controlla quello che è stato costruito

```sh
sh tests/freebsd/check-stage.sh
```

Ogni riga dovrebbe iniziare con `ok`. Se una inizia con `FAIL`, fermati e leggi il messaggio.

## Passo 7: installalo

Diventa root ed esegui l'installatore dalla cartella del progetto:

```sh
su -
cd /home/TUONOME/nested-bhyve-freebsd
sh install.sh
```

Copia il nuovo pezzo di kernel in `/boot/modules` e mette il nuovo bhyve in `/usr/local/nested-vmm`. Il tuo `/usr/sbin/bhyve` normale non viene toccato. Crea anche un gruppo chiamato `vmm`.

Aggiungiti a quel gruppo (sostituisci `TUONOME`):

```sh
pw groupmod vmm -m TUONOME
```

Esci e rientra nella sessione, così il gruppo diventa attivo.

## Passo 8: accendilo

Puoi farlo una volta a mano, oppure farlo succedere a ogni avvio.

**Una volta, a mano.** Installa polkit (chiede la password di amministratore in modo sicuro):

```sh
pkg install polkit
```

Se è caricato il vecchio `vmm`, scaricalo da root. Fallo solo quando non ci sono macchine virtuali accese:

```sh
kldunload vmm
```

Poi, come utente normale:

```sh
sh load.sh
```

Scrivi la password di amministratore quando te la chiede.

**Invece, a ogni avvio.** Da root:

```sh
sh install.sh --boot
```

Poi riavvia.

Controlla che sia caricato:

```sh
kldstat | grep vmm-restore
```

## Passo 9: avvia il guest esterno

Serve un'immagine disco con FreeBSD (`disk.img`) e il firmware UEFI (`pkg install edk2-bhyve`). Come utente normale:

```sh
/usr/local/nested-vmm/bin/bhyve -M -S -o x86.nested_virt=true \
  -c 2 -m 2G -H -s 0,hostbridge \
  -s 2,virtio-blk,/path/to/disk.img \
  -s 31,lpc -l com1,stdio \
  -l bootrom,/usr/local/share/uefi-firmware/BHYVE_UEFI_CODE.fd \
  guestname
```

- `-o x86.nested_virt=true` è l'interruttore magico che dà al guest la sua scatola.
- `-M` vuol dire che la VM sparisce quando chiudi bhyve. È l'unico tipo che un utente normale può creare.
- `-S` mantiene fisse le pagine fisiche del guest esterno. La virtualizzazione annidata richiede memoria bloccata.

## Passo 10: avvia il guest interno

Dentro il guest esterno usa il bhyve normale di FreeBSD come sempre: `kldload vmm`, poi avvia una VM con `bhyve`. Il guest esterno usa FreeBSD standard: dentro non si installa niente di questo progetto.

## Come annullare tutto

Da root:

```sh
kldunload vmm-restore
rm /boot/modules/vmm-restore.ko
rm /usr/local/libexec/nested-vmm-load
rm /usr/local/share/polkit-1/actions/org.nestedbhyve.load.policy
rm -r /usr/local/nested-vmm
```

Se hai usato `--boot`, cancella queste tre righe da `/boot/loader.conf`:

```
vmm_load="YES"
vmm_name="vmm-restore"
hw.vmm.vmx.vept_keep=1
```

Poi `kldload vmm` rimette quello normale.

## Se qualcosa va storto

- **La costruzione fallisce**: controlla che `/usr/src` corrisponda alla tua versione di FreeBSD (passo 2) e che `/tmp/kobj/opt_global.h` esista (passo 3).
- **`load.sh` dice che è caricato un altro vmm**: prima esegui `kldunload vmm` da root.
- **Il computer si blocca o si riavvia**: è il rischio di cui parla l'avviso in cima. Avvia normalmente, poi annulla l'installazione come sopra.
- **Si blocca durante l'avvio, dopo aver usato `--boot`**: nel menu di avvio di FreeBSD scegli "Escape to loader prompt" (tasto `3`), poi scrivi `unset vmm_load` e `boot`. Il computer parte senza il nuovo modulo e puoi annullare l'installazione.
