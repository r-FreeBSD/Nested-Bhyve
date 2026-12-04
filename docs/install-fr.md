# Installer bhyve imbriqué, expliqué simplement

[🇬🇧 English](install-en.md) · [🇮🇹 Italiano](install-it.md) · 🇫🇷 Français · [🇩🇪 Deutsch](install-de.md) · [🇪🇸 Español](install-es.md)

## C'est quoi ?

Imagine une boîte qui peut contenir un petit ordinateur pour de faux. Cette boîte, c'est **bhyve**, le programme de machines virtuelles de FreeBSD. D'habitude, l'ordinateur pour de faux dans la boîte ne peut pas ouvrir sa propre boîte. Ce projet change ça : l'ordinateur pour de faux a lui aussi sa boîte. On appelle ça la virtualisation **imbriquée** :

- **Hôte** : ton vrai ordinateur, sous FreeBSD 15.1.
- **Invité externe** : une machine virtuelle FreeBSD sur l'hôte.
- **Invité interne** : une machine virtuelle qui tourne dans l'invité externe.

Pour cela, on remplace une pièce du noyau FreeBSD (le module `vmm`) par une nouvelle appelée `vmm-restore`.

> **État des tests :** nous avons chargé ce module dans une VM de test FreeBSD 15.1 sous Linux/KVM, et son premier invité FreeBSD imbriqué a démarré. Cela laisse penser que la configuration prévue devrait fonctionner sur un hôte FreeBSD compatible sur matériel réel, mais cela n’a pas encore été vérifié. Le lancement d’un invité supplémentaire (L3) a fait planter le premier invité imbriqué avant le démarrage du micrologiciel. L3 n’est donc pas considéré comme fonctionnel. Voir l’[état du projet](../README.md#status).

## Ce qu'il te faut

1. Un ordinateur avec un processeur **Intel** qui prend en charge VT-x avec EPT. AMD ne marche pas.
2. **FreeBSD 15.1-RELEASE** installé, en 64 bits (amd64).
3. Un compte utilisateur et le mot de passe root.
4. Un accès à Internet pour télécharger.

## Étape 1 : vérifier l'ordinateur

Ouvre un terminal et tape :

```sh
freebsd-version -k
```

Tu dois voir quelque chose qui commence par `15.1`. Vérifie maintenant le processeur :

```sh
grep 'VT-x' /var/run/dmesg.boot
```

Tu dois voir une ligne qui contient `EPT` et `UG`. Sinon, ton ordinateur ne peut pas faire tourner ce projet. Arrête-toi là.

## Étape 2 : récupérer le code source de FreeBSD

La nouvelle pièce du noyau doit être construite pour exactement le FreeBSD que tu utilises : il faut donc son code source dans `/usr/src`. Passe root :

```sh
su -
```

Si `/usr/src/sys` existe déjà, passe à l'étape 3. Sinon :

```sh
fetch https://download.freebsd.org/releases/amd64/15.1-RELEASE/src.txz
tar -C / -xf src.txz
```

## Étape 3 : préparer le « dossier de recettes » du noyau

Toujours en root :

```sh
cd /usr/src/sys/amd64/conf
config -d /tmp/kobj GENERIC
ls /tmp/kobj/opt_global.h
```

La dernière commande doit afficher le nom du fichier : ça veut dire que ça a marché. Si tu utilises ton propre noyau au lieu de GENERIC, mets son nom à la place de `GENERIC`.

Redeviens ton utilisateur normal :

```sh
exit
```

## Étape 4 : récupérer ce projet

Mets le dossier du projet (`nested-bhyve-freebsd`) quelque part dans ton dossier personnel, par exemple en le copiant ou avec `git clone`. Puis entre dedans :

```sh
cd ~/nested-bhyve-freebsd
```

## Étape 5 : le construire

En utilisateur normal (pas root) :

```sh
KERNBUILDDIR=/tmp/kobj sh build.sh
```

Ça prend quelques minutes. À la fin, ça affiche `Built into .../stage`. Rien n'est encore installé : tout est dans le dossier `stage`.

## Étape 6 : vérifier ce qui a été construit

```sh
sh tests/freebsd/check-stage.sh
```

Chaque ligne doit commencer par `ok`. Si une ligne commence par `FAIL`, arrête-toi et lis le message.

## Étape 7 : l'installer

Passe root et lance l'installateur depuis le dossier du projet :

```sh
su -
cd /home/TONNOM/nested-bhyve-freebsd
sh install.sh
```

Il copie la nouvelle pièce du noyau dans `/boot/modules` et met le nouveau bhyve dans `/usr/local/nested-vmm`. Ton `/usr/sbin/bhyve` habituel n'est pas touché. Il crée aussi un groupe appelé `vmm`.

Ajoute-toi à ce groupe (remplace `TONNOM`) :

```sh
pw groupmod vmm -m TONNOM
```

Déconnecte-toi puis reconnecte-toi pour que le groupe soit pris en compte.

## Étape 8 : l'activer

Tu peux le faire une fois à la main, ou à chaque démarrage.

**Une fois, à la main.** Installe polkit (il demande le mot de passe administrateur de façon sûre) :

```sh
pkg install polkit
```

Si l'ancien `vmm` est chargé, décharge-le en root. Fais-le seulement quand aucune machine virtuelle ne tourne :

```sh
kldunload vmm
```

Puis, en utilisateur normal :

```sh
sh load.sh
```

Tape le mot de passe administrateur quand il est demandé.

**Ou bien, à chaque démarrage.** En root :

```sh
sh install.sh --boot
```

Puis redémarre.

Vérifie qu'il est chargé :

```sh
kldstat | grep vmm-restore
```

## Étape 9 : démarrer l'invité externe

Il te faut une image disque avec FreeBSD (`disk.img`) et le micrologiciel UEFI (`pkg install edk2-bhyve`). En utilisateur normal :

```sh
/usr/local/nested-vmm/bin/bhyve -M -S -o x86.nested_virt=true \
  -c 2 -m 2G -H -s 0,hostbridge \
  -s 2,virtio-blk,/path/to/disk.img \
  -s 31,lpc -l com1,stdio \
  -l bootrom,/usr/local/share/uefi-firmware/BHYVE_UEFI_CODE.fd \
  guestname
```

- `-o x86.nested_virt=true` est l'interrupteur magique qui donne sa boîte à l'invité.
- `-M` veut dire que la VM disparaît quand tu fermes bhyve. C'est le seul type qu'un utilisateur normal peut créer.
- `-S` garde fixes les pages physiques de l'invité externe. La virtualisation imbriquée exige une mémoire verrouillée.

## Étape 10 : démarrer l'invité interne

Dans l'invité externe, utilise le bhyve normal de FreeBSD comme d'habitude : `kldload vmm`, puis démarre une VM avec `bhyve`. L'invité externe utilise un FreeBSD standard : rien de ce projet n'est installé dedans.

## Comment tout annuler

En root :

```sh
kldunload vmm-restore
rm /boot/modules/vmm-restore.ko
rm /usr/local/libexec/nested-vmm-load
rm /usr/local/share/polkit-1/actions/org.nestedbhyve.load.policy
rm -r /usr/local/nested-vmm
```

Si tu as utilisé `--boot`, supprime ces trois lignes de `/boot/loader.conf` :

```
vmm_load="YES"
vmm_name="vmm-restore"
hw.vmm.vmx.vept_keep=1
```

Ensuite `kldload vmm` remet le module normal.

## Si quelque chose ne va pas

- **La construction échoue** : vérifie que `/usr/src` correspond à ta version de FreeBSD (étape 2) et que `/tmp/kobj/opt_global.h` existe (étape 3).
- **`load.sh` dit qu'un autre vmm est chargé** : lance d'abord `kldunload vmm` en root.
- **L'ordinateur gèle ou redémarre** : c'est le risque mentionné en haut. Démarre normalement, puis annule l'installation comme ci-dessus.
- **Il plante au démarrage, après avoir utilisé `--boot`** : dans le menu de démarrage de FreeBSD, choisis « Escape to loader prompt » (touche `3`), puis tape `unset vmm_load` et `boot`. L'ordinateur démarre sans le nouveau module, et tu peux annuler l'installation.
